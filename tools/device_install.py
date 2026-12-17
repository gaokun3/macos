"""Install D31 alongside D30 on the identified p5. Default mode verifies only."""

import argparse
import getpass
import json
import os
import re
import shlex
import subprocess as sp
import sys
import tempfile
from pathlib import Path

from collect import READ
from d30 import HASH, MENU, R, digest, require
from device import OUT
from device_package import BACKUP, D31, TARGETS, package
from journal import MARK, records
from probe import GUARD, ssh

# Fixed filenames, no archive extraction, no change to the EFI variables.
# This program is transmitted directly over the existing pinned SSH channel.
REMOTE = r"""
import hashlib,json,os,shutil,stat,struct,subprocess as sp,sys,tempfile
from pathlib import Path
mode,stage,old,new,menu,backup,extra,log,mark,prior=json.loads(sys.argv[1])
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
def verify(root,installed,expected=None):
    values=dict(old)
    if installed:
        values.update(new if expected is None else expected)
        values[backup]=old[menu]
    else:
        for name in [backup,*targets]:
            check(not (root/name).exists(),'existing '+name)
    check(not (root/extra).exists(),'unexpected GPU addon')
    verify_files(root,values)
    check(digest(root/'GK3LOG.BIN')==log,'journal changed')
    print('readback',len(values),'files verified, journal identical, free',shutil.disk_usage(root).free,flush=True)
def write(root):
    stagepath=Path(stage)
    owner=int(os.environ.get('SUDO_UID','-1'))
    info=stagepath.lstat()
    check(stat.S_ISDIR(info.st_mode) and info.st_uid==owner and not info.st_mode & 0o077,'stage owner')
    files={}
    created=[]
    switched=False
    part=menu+'.d31.tmp'
    repair=menu+'.d30.tmp'
    saved=(root/menu).read_bytes()
    def put(name,source,expected):
        path=root/name
        with path.open('xb') as f:
            created.append(name)
            if isinstance(source,bytes): f.write(source)
            else: shutil.copyfileobj(source,f,1024*1024)
            f.flush()
            os.fsync(f.fileno())
        check(digest(path)==expected,'write verification '+name)
    try:
        for i,name in enumerate(new):
            fd=os.open(stagepath/str(i),os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK)
            info=os.fstat(fd)
            check(stat.S_ISREG(info.st_mode) and info.st_uid==owner and 0<info.st_size<200*1024**2,'stage file')
            f=files[name]=os.fdopen(fd,'rb')
            check(hashlib.file_digest(f,'sha256').hexdigest()==new[name],'transfer '+name)
            f.seek(0)
        required=sum(os.fstat(f.fileno()).st_size for f in files.values())
        check(shutil.disk_usage(root).free>required+8*1024**2,'insufficient space')
        check(not (root/repair).exists() and not (root/part).exists(),'unfinished update')
        put(backup,saved,old[menu])
        for name in targets:
            put(name,files[name],new[name])
        put(part,files[menu],new[menu])
        os.sync()
        check(digest(root/menu)==old[menu],'original menu changed')
        os.replace(root/part,root/menu)
        switched=True
        os.sync()
        verify(root,True)
    except BaseException:
        if switched:
            put(repair,saved,old[menu])
            os.replace(root/repair,root/menu)
            os.sync()
        check(digest(root/menu)==old[menu],'manual D30 recovery needed')
        for name in reversed(created):
            (root/name).unlink(missing_ok=True)
        os.sync()
        raise
    finally:
        for f in files.values(): f.close()
# p5 cannot stage a second 136 MiB kernel. Retain checked copies in
# private tmpfs, expose only D30 while overwriting equal-sized D31 files.
def update(root,shadow):
    check(prior and set(prior)==set(new),'missing rollback manifest')
    check(read('findmnt','-T',str(shadow),'-no','FSTYPE')=='tmpfs','backup not in memory')
    changed=[n for n in targets if prior[n]!=new[n]]
    check(changed==[targets[0],targets[0]+'.adt'],'unexpected file changes')
    stagepath=Path(stage)
    owner=int(os.environ.get('SUDO_UID','-1'))
    info=stagepath.lstat()
    check(stat.S_ISDIR(info.st_mode) and info.st_uid==owner and not info.st_mode & 0o077,'stage owner')
    check(shutil.disk_usage(shadow).free>3*sum((root/n).stat().st_size for n in changed),'tmpfs full')
    previous={}
    pending={}
    for i,name in enumerate(new):
        if name not in changed and name!=menu: continue
        previous[name]=shadow/('old'+str(i))
        pending[name]=shadow/('new'+str(i))
        shutil.copyfile(root/name,previous[name])
        check(digest(previous[name])==prior[name],'rollback copy '+name)
        fd=os.open(stagepath/str(i),os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK)
        with os.fdopen(fd,'rb') as src, pending[name].open('xb') as dest:
            info=os.fstat(src.fileno())
            check(stat.S_ISREG(info.st_mode) and info.st_uid==owner,'invalid transfer')
            if name!=menu:
                check(info.st_size==previous[name].stat().st_size,'size change '+name)
            else:
                check(0<info.st_size<8192,'menu size')
            shutil.copyfileobj(src,dest,1<<20)
        check(digest(pending[name])==new[name],'transfer '+name)
    temp=root/(menu+'.staged')
    check(not temp.exists(),'incomplete earlier update')
    def select(src,h):
        try:
            with temp.open('xb') as f:
                f.write(src.read_bytes())
                f.flush()
                os.fsync(f.fileno())
            check(digest(temp)==h,'staged menu')
            os.replace(temp,root/menu)
            os.sync()
            check(digest(root/menu)==h,'active menu')
        finally:
            temp.unlink(missing_ok=True)
    def copy(name,src,h):
        with src.open('rb') as source, (root/name).open('r+b') as out:
            check(os.fstat(out.fileno()).st_size==src.stat().st_size,'payload size')
            shutil.copyfileobj(source,out,1<<20)
            out.flush()
            os.fsync(out.fileno())
        check(digest(root/name)==h,'readback '+name)
    select(root/backup,old[menu])
    print('Verified D31 backup. D30 active alone during payload write.',flush=True)
    try:
        for n in changed:
            copy(n,pending[n],new[n])
        verify_files(root,{n:new[n] for n in targets})
        select(pending[menu],new[menu])
        verify(root,True)
    except BaseException:
        select(root/backup,old[menu])
        for n in changed:
            copy(n,previous[n],prior[n])
        select(previous[menu],prior[menu])
        verify(root,True,prior)
        raise
targets=[n for n in new if n!=menu]
check(mode in ['install','preflight','verify','update'],'mode')
layout()
with tempfile.TemporaryDirectory(dir='/tmp') as td, tempfile.TemporaryDirectory(dir='/tmp') as shadow:
    root=Path(td)
    def visit(rw,installed,expected=None):
        opts=('rw' if rw else 'ro')+',nosuid,nodev,noexec,umask=0077'
        sp.run(['mount','-t','vfat','-o',opts,device,td],check=True)
        try:
            check(read('findmnt','-no','SOURCE','-M',td)==device,'bad mount')
            verify(root,installed,expected)
            if rw:
                if mode=='update':
                    update(root,Path(shadow))
                else:
                    write(root)
        finally:
            sp.run(['umount',td],check=True)
    visit(False,mode in ('verify','update'),prior)
    if mode in ('install','update'):
        visit(True,mode=='update',prior)
        layout()
        visit(False,True)
layout()
print('p5 unmounted. No reboot.')
"""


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


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip")
    parser.add_argument(
        "mode",
        choices=("preflight", "install", "verify", "logs", "update"),
        default="preflight",
        nargs="?",
    )
    args = parser.parse_args()
    ip = args.ip
    sp.run(
        ssh(ip) + [GUARD + 'test -z "$(lsblk -ndo MOUNTPOINTS /dev/nvme0n1p5)"'],
        check=True,
        timeout=18,
    )
    prior = None
    if args.mode == "update":
        _, prior = package(installed=True)
    if args.mode != "logs":
        dest, manifest = package(installed=args.mode == "verify")
    if prior:
        require(prior[D31] != manifest[D31], "kernel already installed")
        require(
            [n for n in TARGETS if manifest[n] != prior[n]]
            == [D31, D31 + ".adt", MENU],
            "requires an equal-layout D31 update",
        )
        require(
            (dest / MENU)
            .read_bytes()
            .startswith((R / "board/D30-Screen.toml").read_bytes()),
            "D30 changed",
        )
    password = (getpass.getpass("Ubuntu sudo: ") + "\n").encode()
    journal = pull(ip, password)
    if args.mode == "logs":
        sp.run(
            [
                sys.executable,
                "-B",
                str(R / "tools/journal.py"),
                str(journal),
                "--d31",
                "--after",
                (OUT / "journal-before").read_text().strip()
                if (OUT / "journal-before").is_file()
                else "2280",
            ],
            check=True,
        )
        return
    stage = ""
    try:
        if args.mode in ("install", "update"):
            cmd = (
                GUARD
                + """test "$(findmnt -T /tmp -no FSTYPE)" = tmpfs
umask 077
mktemp -d /tmp/gaokun.XXXXXXXXXXXX"""
            )
            name = sp.check_output(ssh(ip) + [cmd], timeout=20, text=True).strip()
            require(
                re.fullmatch("/tmp/gaokun[.][A-Za-z0-9]{12}", name),
                "wrong staging path",
            )
            stage = name
            for i, path in enumerate(TARGETS):
                if prior and manifest[path] == prior[path]:
                    continue
                with (dest / path).open("rb") as source:
                    sp.run(
                        ssh(ip) + [GUARD + f"umask 077; set -C; cat > {stage}/{i}"],
                        stdin=source,
                        timeout=200,
                        check=True,
                    )
        setup = json.dumps(
            [
                args.mode,
                stage,
                HASH,
                {p: manifest[p] for p in TARGETS},
                MENU,
                BACKUP,
                D31 + ".gpuaddon",
                digest(journal),
                MARK.hex(),
                prior,
            ]
        )
        privileged(ip, ["/usr/bin/python3", "-I", "-c", REMOTE], password, setup)
        if args.mode in ("install", "update"):
            tmp = OUT / "installed.new"
            tmp.write_text(manifest[D31] + "\n")
            tmp.replace(OUT / "installed")
            (OUT / "journal-before").write_text(
                str(max(records(journal.read_bytes())[0])) + "\n"
            )
    finally:
        if stage:
            paths = [f"{stage}/{i}" for i in range(len(TARGETS))]
            sp.run(
                ssh(ip)
                + [GUARD + shlex.join(["rm", "-f", "--", *paths]) + "\nrmdir " + stage],
                timeout=30,
                check=True,
            )


if __name__ == "__main__":
    main()
