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
from wifi import services
from d30 import HASH, KERNEL, MENU, R, digest, require
from device import OUT
from device_package import (
    validate_gpu_options,
    validate_fp_options,
    validate_video_options,
    BACKUP,
    CA_PACE, APP_METAL, DISP_REP, NVME_APST, WIFI_PS, WIFI_CSCAN, GMU_BW, DCVS_VIDEO, UNCORE_POWER, LLCC, HW_CURSOR, GK_PT, PRESENT_KEEP, PROFILE, PROFILE_BASE, PROFILE_KEY, compact, effective, expand, SWAP_DISPATCH, FLEX_MODES, CPU8, CPUFREQ, WIFI_EARLY,
    D31,
    DISPLAY_IRQ,
    GPU_FENCE,
    GPU_STATS,
    GPU_DCVS,
    GPU_CACHE,
    WIFI_PROBE,
    WIFI_PAGING,
    WIFI_TAIL, WIFI_IPCR, WIFI_QMI, WIFI_W5, WIFI_JOIN, WIFI_DP, USBC_PORTS, USBC_RESET,
    BT_SURVEY,
    USBC_SURVEY,
    GPU_PREFLIGHT,
    NM_PROBE,
    TOUCH_SPI,
    TOUCH_GENI,
    TOUCH_SYNC,
    TOUCH_IDLE,
    IMPORT_UNLOCK,
    TOUCH_FHOP,
    TOUCH_IRQ,
    PAR_PERPROC,
    WARM_RATE,
    AUTO_DRR,
    EC_INFO,
    ESP_RW,
    SE6_PROBE,
    TOUCH_12M,
    DPU_HZ,
    DPU_PROBE, MDSS_ROUTE, LIVE_DCVS, LIVE_BO, LIVE_COH, NM_SANDBOX, DPU_PAIR,
    FRAME_TRACE,
    FLAT_RUNS,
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
    OSK_LOGIN,
    PMAP_SLICE,
    CA_8BIT,
    HANDOFF_RETRY,
    EPSS_RETRY,
    LIVE_WAKE,
    menu,
    options,
    package,
    service_trust,
    requires_mp_probe,
    validate_mp_update,
)
from journal import MARK, records
from native_releases import VARIANTS
from probe import GUARD, READ, ssh

# Temporary W6 input on unencrypted FAT. Only the digest is retained locally.
# The four KiB record, like a passphrase, grants access. Never package it.

def _expand_cpu8_adt(original):
    """Ensure Gaokun3 ADT has the verified 8-core CPU topology (idempotent)."""
    from rebuild import U, X, adt_board, props
    import release_apfs

    sys.path.insert(0, str(U / "scripts"))
    from unixnu.devicetree import generate, node
    from unixnu.profiles import merge

    cpus = "/device-tree/cpus"
    seven = [0, 2, 3, 4, 5, 6, 7]
    base = props(original)
    if cpus + "/cpu7" in base:
        for i in range(8):
            item = base[cpus + f"/cpu{i}"]
            require(item["reg"] == (i << 8).to_bytes(4, "little")
                    and item["cluster-type"] == (b"E" if i < 4 else b"P") + bytes(3)
                    and item["state"] == (b"waiting\0" if i else b"running\0")
                    and item["name"] == f"cpu{i}".encode() + b"\0", "invalid 8-core CPU topology")
        require(base["/device-tree/psci"]["method"] == b"smc\0", "expected PSCI SMC")
        return original
    config = tomllib.loads((U / "profiles/os" / ("macos-27.3-" + release_apfs.BUILD) / "profile.toml").read_text())
    with tempfile.TemporaryDirectory() as temp:
        dtb = Path(temp) / "cpu8.dtb"
        sp.run(["dtc", "-I", "dts", "-O", "dtb", "-o", dtb,
                "-i", R / "board/gaokun3/dts",
                "-i", X / "src/Gaokun3-UniXNU/UniXNU-sc8280xp-common/dts", "-"],
               input=b'/include/ "gaokun3.dts"\n&cpu1 { status = "okay"; };\n', check=True)
        full = props(generate(dtb, merge(config, adt_board(release_apfs.BUILD)),
                              unique_chip_id="1", trust=True, addon=True, root_policies=True))

    def group(tree, order):
        rows = []
        for i, affinity in enumerate(order):
            leaf = f"cpu{i}"
            item = tree[cpus + "/" + leaf]
            require(item["reg"] == (affinity << 8).to_bytes(4, "little")
                    and item["cluster-type"] == (b"E" if affinity < 4 else b"P") + bytes(3)
                    and item["state"] == (b"waiting\0" if i else b"running\0")
                    and item["name"] == leaf.encode() + b"\0", "invalid CPU topology")
            rows.append(node(leaf, [(k, v) for k, v in item.items() if k != "name"]))
        return node("cpus", children=rows)

    for i, physical in enumerate(seven):
        a, b = [dict(tree[cpus + "/cpu" + str(n)]) for tree, n in ((base, i), (full, physical))]
        a["name"] = b["name"]
        require(a == b, "baseline CPU changed")
    expected = dict(full[cpus + "/cpu2"], name=b"cpu1\0", reg=(256).to_bytes(4, "little"))
    require(full[cpus + "/cpu1"] == expected, "unexpected cpu@100 description")
    old, new = group(base, seven), group(full, range(8))
    require(original.count(old) == 1 and base["/device-tree/psci"]["method"] == b"smc\0",
            "expected one original seven-core CPU group with SMC")
    output = original.replace(old, new)
    verify = dict(base)
    verify.update({k: v for k, v in full.items() if k.startswith(cpus + "/")})
    require(props(output) == verify and (len(output) + 4095) // 4096 == (len(original) + 4095) // 4096,
            "unrelated ADT drift or boot payload moved")
    return output


JOIN_FILE = "WIFI_FW/GK3JOIN.BIN"


def join_ssid(selector, survey):
    require(re.fullmatch(r"j5745[0-9a-f]{24}", selector) and survey["completed_cleanly"],
            "need a clean targeted 5 GHz survey")
    matches = []
    for row in survey["networks"]:
        bssid = bytes.fromhex(row["bssid"])
        ssid = bytes.fromhex(row["ssid_hex"])
        if (row["mhz"] == 5745 and row["rsn"] and len(bssid) == 6 and not bssid[0] & 1
                and 1 <= len(ssid) <= 32
                and hashlib.sha256(bssid + ssid).hexdigest()[:24] == selector[5:]):
            matches.append(ssid)
    require(len(matches) == 1, "test network not uniquely matched")
    return matches[0]


def join_input(selector, ssid, password):
    require(8 <= len(password) <= 63 and all(32 <= b <= 126 for b in password),
            "expected a temporary ASCII WPA2 passphrase")
    key = hashlib.pbkdf2_hmac("sha1", password, ssid, 4096, 32)
    return (b"GK3PMK01" + bytes.fromhex(selector[5:]) + key).ljust(4096, b"\0")


def prepare_join(old, new, settings, flags, scan):
    # Include the owned file in every preflight, readback and retirement.
    # A menu-only rollback retires it *after* successful menu readback.
    previous = options(settings.get("flags", ""))
    if previous.get(WIFI_DP) in ("2", "3", "4"):
        tag = settings.get("join_sha256", "")
        require(re.fullmatch("[0-9a-f]{64}", tag), "missing join digest")
        old[JOIN_FILE] = tag
    if old is new or effective(flags).get(WIFI_DP) not in ("2", "3", "4"):
        require(not scan, "unexpected survey")
        return None
    selector = effective(flags)[WIFI_JOIN]
    if JOIN_FILE in old:
        require(not scan and selector == previous[WIFI_JOIN], "retire previous join first")
        new[JOIN_FILE] = old[JOIN_FILE]
        return None
    require(scan and sys.stdin.isatty(), "first w6=2/3/4 update requires --wifi-scan and terminal")
    ssid = join_ssid(selector, json.loads(Path(scan).read_text())["wifi_w5"])
    # Do not fall back to an echoed prompt on a terminal lacking echo control.
    import warnings
    with warnings.catch_warnings():
        warnings.simplefilter("error", getpass.GetPassWarning)
        blob = join_input(selector, ssid, getpass.getpass("Temporary Wi-Fi passphrase: ").encode())
    new[JOIN_FILE] = hashlib.sha256(blob).hexdigest()
    return blob


# Fixed filenames, no archive extraction, no change to the EFI variables.
# This program is transmitted directly over the existing pinned SSH channel.
REMOTE = r"""
import hashlib,json,os,shutil,stat,struct,subprocess as sp,sys,tempfile
from pathlib import Path
mode,stage,old,new,menu,extra,log,mark,retired,data_sectors,visor=json.loads(sys.argv[1])
device="/dev/nvme0n1p5"
# Visor e27d18e config_bls.c keeps the volume handle of this record.
# A manual entry in the Ubuntu boot.conf would suppress auto-discovery.
bls_name="loader/entries/gaokun3-unixnu.conf"
bls_data=b"title macOS 27.3 - UniXNU\nversion 26C62\nefi /EFI/BOOT/BOOTAA64.EFI\n"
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
    if mode in ('single','update'):
        # Reject pre-expansion kernels on a larger Data volume, including
        # restores. Check the live GPT as well as the kernel's disk view.
        disk='/dev/nvme0n1'
        parts=json.loads(read('sfdisk','--json',disk))['partitiontable']
        if data_sectors==[265562112]:
            by_node={p["node"]:p for p in parts["partitions"]}
            store=by_node.get(disk+"p6",{})
            check(parts["sectorsize"]==512 and store.get("start")==734652416 and
                  store.get("size")==265562112 and store.get("name")=="macOS" and
                  store.get("type","").lower()=="7c3457ef-0000-11aa-aa11-00306543ecac" and
                  store.get("uuid","").lower()=="bc7f75c9-4409-4704-829e-a929708bf65c" and
                  not any(disk+"p"+str(n) in by_node for n in (7,8,9,10,13)),
                  'shared APFS layout mismatch')
            check(int(read("blockdev","--getsz",disk+"p6"))==265562112 and
                  read("lsblk","-ndo","START",disk+"p6")=="734652416","stale shared APFS view")
            with open(disk+"p6","rb",buffering=0) as apfs:
                nx=apfs.read(4096)
                check(nx[32:36]==b"NXSB" and struct.unpack_from("<IQ",nx,36)==(4096,33195264),
                      "missing shared APFS store")
        else:
            data=[p for p in parts['partitions'] if p['node']==disk+'p9']
            check(parts['sectorsize']==512 and len(data)==1 and data[0]['start']==777119744,
                  'unexpected Data location')
            blocks=data[0]['size']
            check(blocks in (67108864,223094784) and blocks in data_sectors,
                  'incompatible Data size for this kernel, p5 unchanged')
            check(int(read('blockdev','--getsz',disk+'p9'))==blocks,
                  'stale p9 size, p5 unchanged')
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
def check_bls(root,required):
    path=root/bls_name
    if not path.exists():
        check(not required,'missing Visor entry')
        return
    check(path.is_file() and path.stat().st_size==len(bls_data) and
          path.read_bytes()==bls_data,'conflicting Visor entry')
    check(digest(root/'EFI/BOOT/BOOTAA64.EFI')==
          '73db76bf1c825021f8e13eef3257f4496c03726d9d6c366545c1b4c93e9afbca',
          'unexpected UniXNU loader')
    print('Visor BLS entry and p5 UniXNU target verified',flush=True)
def verify(root,expected):
    verify_files(root,expected)
    check_bls(root,visor and (mode=='verify' or expected is new and mode=='update'))
    check(extra in expected or not (root/extra).exists(),'unexpected addon')
    check(digest(root/'GK3LOG.BIN')==log,'journal changed')
    aux='WIFI_FW/GK3JOIN.BIN'
    if aux in expected:
        check((root/aux).stat().st_size==4096,'join input size')
        print('separate join input verified',flush=True)
    elif aux in new:
        check((root/aux).parent.is_dir() and not (root/aux).exists(),'unowned join path')
    print('verified',len(expected)-int(aux in expected),'files, journal identical, free',shutil.disk_usage(root).free,flush=True)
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
        if visor and not (root/bls_name).exists():
            path=root/bls_name
            path.parent.mkdir(parents=True,exist_ok=True)
            pending=bls_name+'.incoming'
            put(pending,bls_data,hashlib.sha256(bls_data).hexdigest())
            os.rename(root/pending,path)
            created.append(path)
            check_bls(root,True)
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


MACOS_ESP_GUARD = r'''
set -eu
export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C
umask 077
dev=/dev/disk0s5
test "$(sw_vers -buildVersion)" = 26C62
ioreg -r -c GaokunNvmeBlock -l -w0 | grep -q '"GaokunEspWritable" = Yes'
info=$(diskutil info -plist "$dev")
field() { printf '%s' "$info" | plutil -extract "$1" raw -o - -; }
test "$(field VolumeName)" = MAC27EFI
test "$(field TotalSize)" = 1073741824
test "$(field DiskUUID | tr A-F a-f)" = 2064b796-031c-422d-bafc-a331e5832d5c
if mount | grep -q "^$dev "; then echo "ESP already mounted" >&2; exit 1; fi
dir=$(mktemp -d /private/tmp/gk3-esp.XXXXXXXX)
sample=
cleanup() {
    if mount | grep -Fq "$dev on $dir "; then
        if [ -n "$sample" ] && [ -f "$sample" ]; then rm -f "$sample"; fi
        umount "$dir"
    fi
    rmdir "$dir"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
chain() {
  /usr/bin/perl -e '
    open my $d,"<","/dev/rdisk0s5" or die "open";
    sub get { my($off,$n)=@_; sysseek($d,$off,0) == $off or die "seek";
      sysread($d,my $b,$n)==$n or die "short"; return $b; }
    my $r=get(4128*512,4096); my $hits=0;
    for(my $i=0;$i<4096 && ord(substr($r,$i,1));$i+=32) {
      next unless substr($r,$i,11) eq "GK3LOG  BIN";
      my ($attr,$hi,$lo,$len)=unpack("x11Cx8vx4vV",substr($r,$i,32));
      die "directory" unless $attr==32 && (($hi<<16)|$lo)==172780 && $len==4194304;
      ++$hits;
    }
    die "journal" unless $hits==1;
    for my $fat (32,2080) {
      my $h=get(512*$fat,512);
      die "dirty FAT" unless (unpack("x4V",$h)&0xc000000)==0xc000000;
      my $links=get(($fat+int(172780/128))*512,9*512);
      my @v=unpack("V1024",substr($links,4*(172780%128)));
      for(0..1022){die "link" unless $v[$_]==172781+$_;}
      die "end" unless $v[1023]>=0xffffff8 && $v[1023]<=0xfffffff;
    }
    die "marker" unless substr(get((4128+172778*8)*512,512),0,8) eq "GK3LOG01";
  '
}
chain
'''


def macos_esp_test():
    """Generate the bounded FSKit smoke test for the installed release, via pinned SSH.

    The running kernel continues updating journal records. Check the marker,
    directory and both FATs, never compare or rewrite the live log contents.
    """
    current = (OUT / "installed").read_text().strip()
    plan, _ = deployment(SLOT.read_text().strip(), installed=True)
    require(len(plan) == 9 and plan[SLOT.read_text().strip()] == current and
            b"gaokun-esp-rw=1" in (OUT / "installed-options.json").read_bytes(),
            "expected a verified release ESP-RW installation")
    return MACOS_ESP_GUARD + r'''mount -F -t msdos -o rw,nobrowse,noexec,nosuid,nodev "$dev" "$dir"
mount | grep -F "$dev on $dir " | grep -q fskit
test -d "$dir/EFI/UniXNU"
sample=$(mktemp "$dir/EFI/UniXNU/GK3TEST.XXXXXXXX")
printf '%s' 'Gaokun3 FSKit' > "$sample"
sync
umount "$dir"
chain
mount -F -t msdos -o rw,nobrowse,noexec,nosuid,nodev "$dev" "$dir"
test "$(cat "$sample")" = "Gaokun3 FSKit"
rm "$sample"
sample=
sync
umount "$dir"
chain
mount -F -t msdos -o rdonly,nobrowse,noexec,nosuid,nodev "$dev" "$dir"
(cd "$dir" && /usr/bin/shasum -a 256 -c - <<'GK3MANIFEST'
''' + macos_manifest(plan) + '''GK3MANIFEST
)
umount "$dir"
echo "FSKit write, remount, readback, delete, journal chain, 9/9 and unmount OK"
'''


def macos_manifest(plan):
    require(all(re.fullmatch(r"[A-Za-z0-9_./-]+", name) and ".." not in name
                and not name.startswith("/") and re.fullmatch("[a-f0-9]{64}", h)
                for name, h in plan.items()), "unsafe manifest")
    return ''.join(f"{h}  {name}\n" for name,h in sorted(plan.items()))



# #63426 known bootable M5. Signed TB710FU 0042 adaptation is a separate
# addon. Resolve both by archive digest, never by a mutable plugin directory.
M5_REF = "c199768438d7d3e1593085a414b86758f17204c85455251b19ac6df2e1da8dd6"
WS_PLUGINS = {
    "nm-m5": "321dcd3053fbce2f210352845f895d8c0e0a6208278279205aba050f9bda867a",
    "nm-ws": "6121e391b1ceea277fb6de48456e9128cf82c37c4c3064e833b8de535a41437d",
}




# #86393: exact 26C62 seven-core fallback including original ADT/seed, M5
# and trust. Do not select an unrelated candidate after a failed early boot.
CPU7_REF = "6d0903e602320f63afe2aca7d5e3e955154259c76625471a7025dc2a2b1ae466"
CPU8_REF = "6b12e6d51add484e56905a2eebf7288c78ecbd68ffc6e8a143c5781ce5e0c136"  # #89106
WIFI_DESKTOP_REF = "1b9f2b8031b1e2f63237c2bfd2a20fa0fcedb8a483a1a80afb2d46345d89dc0c"  # #91732
UBWC_MENU = ("nm-ubwc-live", "nm-ubwc-back")
PACKED_REF = "36950a4d2271b1beb06e65969a33431554f6302fb9601fb1d42a12b9b1c63e98"  # #92915
IMPORT_REF = "7a3b04aca1e01e301b418b9f606257b37cf2fb93a48e0196544c71e8b68a475e"  # #93497
SOURCE_REF = "3dd14401a66791b69ab97ba02bfb39dd872ec5e90c235c0928b3f9cf3129275d"  # #94238
BOUNDED_REF = "ae894bdda72f948cbb9ee4aadc713b4a207e667b445a6eb68278bedc68b34154"  # #94930
POST_V0_REF = "c8743b57c0e58f4eecdf3a2a0dad219c8b7482879fe45be4f76a51a3da85e4a2"  # #95611, proof method unreachable
POST_REF = "8cffe2ff2fbb3b443632f9778730e772e46320939c2278fa32d4760bc9435e12"  # #96014, no producer pacing
PACE_REF = "d2b46565e114e6ff8e28910ea56ef2f4ab35c48ae26aa0b0e20b0aa1381a3061"  # #96630
COLOR_REF = "ce3d323aa0c9af678122397d8d73b387de0859ee822b33587e3425560621d87b"  # #97311
FLOW_MENU = ("nm-flow", "nm-flow-off")
FLOW_REF = "81c7d69539b91410fb5967e2cd97a1dc0eda5f2d22e437cc6ac88038f2285e41"  # #97966
LIVE_MENU = ("nm-live", "nm-live-off")
LIVE_REF = "b7c841c59d6228c936e406ea4e2da8510d29587ed96f98db52e028ee1258e1e0"  # #98552
VIEW_REF = "8a21412bdd8990559f5637ffdbcba1d976702c6469ad8af646fa8dacfee52209"  # #99115
PAID_REF = "ad7040b1d96da72c770f2e7ff33cd754ccc2bda665ad40d21d8215a4df60759c"  # #99763
QUIET_REF = "4b687d760ea02ebd4a0baa1509db79b9996a962b9168a8e44fe5d2c1346e7885"  # #100423
BLIT_REF = "690bc9ab5179ba788453d15c4039fd3fee1fbe990232ecc2010c0112c0744d8e"  # #101475
# Same signed plugin and cache policy. Forward switches require the exact
# prior kernel. The reverse entry names its verified image, not the candidate.
EARLY_REF = "c95f4a1080477b616afb6383c0fdab00d89490fb15f45bf349be1ad9ee8ef1fb"  # #101993
TILE_PLUGIN = "a5d25159842fb141fd00621bb2e467f12e50aba3d2be4582fcef32b99f7c8ff3"
# M8 + NativeMetal 7b8620c compositor capture-sync exemption (gkh=7 unchanged).
CAPFIX_PLUGIN = "ba4cd6a0d08e1716c4f9f5fe8ce5b6d156596501ed6d850b50e2bfb9d818626b"
CAPFIX_BASE_REF = "a8dfcc31c5e5fc1571737e28d47eba0131250340f1678e5a68469b429d2a192b"  # gk3 + gkp kernel with M8
# Verified M8 performance baseline #112061 (be303429, capfix plugin, gkh=7). nm-gmem-off returns here.
M8_VERIFIED_REF = "be303429c5baec59fec02e5873ecd5c5d1d34883724faac0539768b725a32e78"
# M9 (gkh=8): GMEM binning + private color UBWC4, combined with the capture-sync exemption.
GMEM_PLUGIN = "816866d292ab3b0c61cabcec537c61a3cd0e193622e5982ff55a50a6e66b2302"  # signed M9 GMEM + capfix plugin
GMEM_MENU = ("nm-gmem", "nm-gmem-off")
VIEW_MENU = {
    "nm-tile": ("6", "7", EARLY_REF), "nm-tile-off": ("7", "6", EARLY_REF),
    "nm-early": ("5", "6", BLIT_REF), "nm-early-off": ("6", "5", BLIT_REF),
    "nm-view": ("1", "2", LIVE_REF), "nm-view-off": ("2", "1", LIVE_REF),
    "nm-paid": ("2", "3", VIEW_REF), "nm-paid-off": ("3", "2", VIEW_REF),
    "nm-quiet": ("3", "4", PAID_REF), "nm-quiet-off": ("4", "3", PAID_REF),
    "nm-blit": ("4", "5", QUIET_REF), "nm-blit-off": ("5", "4", QUIET_REF),
}
LIVE_PLUGIN = "f9e44b80bba5a0f981c9ca9c8c8559d0e9db582ef79020d9027bd00d2d680f32"
COLOR_MENU = ("nm-bgra", "nm-bgra-off")
POST_PLUGIN = "8a11fe44cd8b9653d993546d3262291bc178e9110dd271c9d8e335a2ba9964c0"
POST_MENU = ("nm-post", "nm-post-off")
BOUNDED_MENU = ("nm-bounded", "nm-bounded-off")
IMPORT_MENU = {"nm-imports": ("46", "7"), "nm-imports-off": ("478", "6"), "nm-lease": ("78", "4"),
               "nm-source": ("7", "8"), "nm-source-off": ("8", "7")}
CPU_MENU = {"cpu8-probe": "1", "cpu8": "2", "cpu8-off": None}


def control_flags(flags, selection):
    if selection in ("gk3", "gk3-off"):
        # gk3 moves verified defaults into GaokunProfile.def; gk3-off writes
        # them back as literal tokens. Both resolve to the same values.
        result = compact(flags) if selection == "gk3" else expand(flags)
        require(effective(result) == {**effective(flags), **({PROFILE_KEY: "1"} if selection == "gk3" else {})}
                or selection == "gk3-off", "profile conversion changed an effective option")
        options(result)
        return result
    if selection in ("nm-capfix", "nm-capfix-off"):
        # Same menu; the gpuaddon swap is checked in macos_plan.
        require(effective(flags).get(HANDOFF_RETRY) == "7", "capture fix extends the M8 desktop")
        options(flags)
        return flags
    if selection in ("nm-apps", "nm-apps-off"):
        on = selection == "nm-apps"
        require((APP_METAL in effective(flags)) != on, "app Metal already in requested state")
        clean = " ".join(t for t in flags.split() if t.partition("=")[0] != APP_METAL)
        result = clean + " " + APP_METAL + "=1" if on else clean
        options(result)
        return result
    if selection in ("nm-pt", "nm-pt-off"):
        on = selection == "nm-pt"
        require((GK_PT in effective(flags)) != on, "page-table diagnostic already in requested state")
        clean = " ".join(t for t in flags.split() if t.partition("=")[0] != GK_PT)
        result = clean + " " + GK_PT + "=1" if on else clean
        options(result)
        return result
    if selection in ("nm-keep", "nm-keep-off"):
        keep = selection == "nm-keep"
        require((PRESENT_KEEP in effective(flags)) != keep, "persistent handoff already in requested state")
        clean = " ".join(t for t in flags.split() if t.partition("=")[0] != PRESENT_KEEP)
        result = clean + " " + PRESENT_KEEP + "=1" if keep else clean
        options(result)
        return result
    # Every other control, and every older kernel it may select, works on
    # literal tokens. gk3 can be re-applied once the target supports it.
    if PROFILE_KEY in options(flags):
        flags = expand(flags)
    if selection in GMEM_MENU:
        cfg = effective(flags)
        on = selection == "nm-gmem"
        require(cfg.get(LIVE_WAKE) == "1" and cfg.get(HANDOFF_RETRY) == ("7" if on else "8"),
                "nm-gmem requires M8 gkh=7 gkl=1; nm-gmem-off requires M9 gkh=8 gkl=1")
        token = f"{HANDOFF_RETRY}={cfg[HANDOFF_RETRY]}"
        result = " ".join(f"{HANDOFF_RETRY}=8" if t == token and on else
                          f"{HANDOFF_RETRY}=7" if t == token else t for t in flags.split())
        require(effective(result).get(HANDOFF_RETRY) == ("8" if on else "7"), "gmem flow token missing")
        options(result)
        # Re-compact to gk3=1: the expanded menu duplicates base tokens the release args already carry.
        return compact(result)
    # Walk backwards only for explicitly supported recovery targets.
    # Never normalize an out-of-order forward step onto a different base.
    if selection in ("nm-tile-off", "nm-early-off", "nm-blit-off", "nm-quiet-off", "nm-paid-off", "nm-view-off", "nm-live-off",
                     "nm-post-off", "nm-bounded-off", "nm-source-off", "nm-imports-off",
                     "nm-ubwc-back", "cpu8-off", "turnip-restore", "wifi-desktop"):
        for mode,back in (("7","nm-tile-off"), ("6","nm-early-off"), ("5","nm-blit-off"), ("4","nm-quiet-off"), ("3","nm-paid-off")):
            if f"{HANDOFF_RETRY}={mode}" in flags.split() and selection != back:
                if selection in VIEW_MENU and int(VIEW_MENU[selection][0]) >= int(mode):
                    break
                flags = control_flags(flags, back)
    if selection in VIEW_MENU:
        cfg = effective(flags)
        before, after, _ = VIEW_MENU[selection]
        require(cfg.get(LIVE_WAKE) == "1" and cfg.get(HANDOFF_RETRY) == before,
                "expected a native surface mode transition")
        result = " ".join(f"{HANDOFF_RETRY}={after}" if t == f"{HANDOFF_RETRY}={before}" else t
                          for t in flags.split())
        options(result)
        return result
    if f"{HANDOFF_RETRY}=2" in flags.split():
        require(selection in ("nm-live-off", "nm-post-off", "nm-bounded-off", "nm-source-off",
                              "nm-imports-off", "nm-ubwc-back", "cpu8-off", "turnip-restore", "wifi-desktop"),
                "return to #98552 with nm-view-off first")
        flags = control_flags(flags, "nm-view-off")
    if selection in LIVE_MENU:
        cfg = effective(flags)
        enable = selection == "nm-live"
        require((LIVE_WAKE not in cfg) == enable and
                cfg.get(HANDOFF_RETRY) == cfg.get(EPSS_RETRY) == "1",
                "expected an M6/M7 wake transition")
        result = (f"{flags} {LIVE_WAKE}=1" if enable else
                  " ".join(t for t in flags.split() if t != LIVE_WAKE + "=1"))
        options(result)
        return result
    if any(t.partition("=")[0] == LIVE_WAKE for t in flags.split()):
        require(selection in ("nm-post-off", "nm-bounded-off", "nm-source-off", "nm-imports-off",
                              "nm-ubwc-back", "cpu8-off", "turnip-restore", "wifi-desktop"),
                "return to #97966 with nm-live-off first")
        flags = control_flags(flags, "nm-live-off")
    if selection == "nm-flow":
        control = control_flags(flags, "nm-bgra-off")
        result = f"{control} {HANDOFF_RETRY}=1 {EPSS_RETRY}=1"
        options(result)
        return result
    if selection == "nm-flow-off" or any(t.partition("=")[0] in (HANDOFF_RETRY, EPSS_RETRY)
                                         for t in flags.split()):
        cfg = effective(flags)
        require(cfg.get(HANDOFF_RETRY) == cfg.get(EPSS_RETRY) == "1",
                "expected paired handoff and EPSS trial")
        flags = " ".join(t for t in flags.split() if t.partition("=")[0] not in (HANDOFF_RETRY, EPSS_RETRY))
        if selection == "nm-flow-off":
            return control_flags(flags, "nm-bgra")
        if selection == "nm-bgra-off":
            return flags
    if selection in COLOR_MENU:
        cfg = effective(flags)
        enable = selection == "nm-bgra"
        require(cfg.get(DPU_PAIR) == "9" and (CA_8BIT not in cfg) == enable,
                "expected the matching M6 source format")
        result = (flags + " " + CA_8BIT + "=1" if enable else
                  " ".join(t for t in flags.split() if t != CA_8BIT + "=1"))
        options(result)
        return result
    if selection == "nm-post-off" and CA_8BIT in effective(flags):
        flags = control_flags(flags, "nm-bgra-off")
    if selection in POST_MENU:
        before, after = ("8", "9") if selection == "nm-post" else ("9", "8")
        cfg = effective(flags)
        require(cfg.get(DPU_PAIR) == before and cfg.get(PMAP_SLICE) == "1"
                and cfg.get(CPU8) == "2" and cfg.get(LIVE_BO) == "5"
                and cfg.get(SWAP_DISPATCH) == "1", "requires bounded M5/M6 and BO5")
        tokens = flags.split()
        tokens[tokens.index(DPU_PAIR + "=" + before)] = DPU_PAIR + "=" + after
        result = " ".join(tokens)
        options(result)
        return result
    if effective(flags).get(DPU_PAIR) == "9" and (
            selection in IMPORT_MENU or selection in ("nm-bounded-off", "cpu8-off", "turnip-restore",
                                                       "nm-ubwc-back", "wifi-desktop")):
        flags = control_flags(flags, "nm-post-off")
    if selection in BOUNDED_MENU:
        current = effective(flags)
        enable = selection == "nm-bounded"
        require(current.get(DPU_PAIR) == "8" and current.get(CPU8) == "2"
                and current.get(LIVE_BO) == "5" and current.get(SWAP_DISPATCH) == "1"
                and current.get(PMAP_SLICE) == (None if enable else "1"),
                "expected the eight-core descriptor desktop and a bounded removal change")
        result = (flags + " " + PMAP_SLICE + "=1" if enable else
                  " ".join(t for t in flags.split() if t != PMAP_SLICE + "=1"))
        options(result)
        return result
    if effective(flags).get(DPU_PAIR) == "8" and PMAP_SLICE in effective(flags) and (
            selection in IMPORT_MENU or selection in ("cpu8-off", "turnip-restore", "nm-ubwc-back", "wifi-desktop")):
        flags = control_flags(flags, "nm-bounded-off")
    if selection in IMPORT_MENU:
        accepted, end = IMPORT_MENU[selection]
        current = effective(flags)
        start = current.get(DPU_PAIR)
        require(start in tuple(accepted) and current.get(CPU8) == "2" and
                current.get(LIVE_BO) == "5" and current.get(SWAP_DISPATCH) == "1",
                "expected eight-core BO5 with a supported panel mode")
        tokens = flags.split()
        tokens[tokens.index(DPU_PAIR + "=" + start)] = DPU_PAIR + "=" + end
        result = " ".join(tokens)
        options(result)
        return result
    if selection in ("cpu8-off", "turnip-restore", "nm-ubwc-back", "wifi-desktop") and effective(flags).get(DPU_PAIR) in ("7","8"):
        flags = control_flags(flags, "nm-imports-off")
    if selection in ("wifi-early", "wifi-desktop", "nm-ubwc-back", "cpu8-off", "turnip-restore", "nm-m5"):
        current = effective(flags)
        flags = " ".join(t for t in flags.split() if t.partition("=")[0] != WIFI_EARLY)
        if selection in ("wifi-early", "wifi-desktop"):
            early = selection == "wifi-early"
            require(current.get(WIFI_PROBE) == "5" and early != (WIFI_EARLY in current),
                    "expected a change in ath11k launch timing")
            result = flags + " " + WIFI_EARLY + "=1" if early else flags
            options(result)
            return result
    if selection in ("cpu8-off","turnip-restore") and effective(flags).get(DPU_PAIR)=="6":
        flags=control_flags(flags,"nm-ubwc-back")
    if selection in UBWC_MENU:
        start,end=("5","6") if selection=="nm-ubwc-live" else ("6","5")
        current=effective(flags)
        require(current.get(DPU_PAIR)==start and current.get(CPU8)=="2",
                "expected the CPU8 desktop with gk-pair="+start)
        result=flags.replace(DPU_PAIR+"="+start,DPU_PAIR+"="+end)
        options(result)
        return result
    if selection in CPU_MENU or selection == "turnip-restore":
        active = effective(flags).get(CPU8)
        clean = " ".join(t for t in flags.split() if t.partition("=")[0] != CPU8)
        if selection in CPU_MENU:
            mode = CPU_MENU[selection]
            require(active != mode, "CPU8 already in requested mode")
            result = clean if not mode else (clean + " " + CPU8 + "=" + mode).strip()
            options(result)
            return result
        flags = clean
    if selection in ("nm-ubwc", "nm-ubwc-off"):
        before, after = ("4", "5") if selection == "nm-ubwc" else ("5", "4")
        active = effective(flags)
        require(active.get(DPU_PAIR) == before and active.get(LIVE_BO) == "5",
                "expected BO5 with gk-pair=" + before)
        result = flags.replace(DPU_PAIR + "=" + before, DPU_PAIR + "=" + after)
        options(result)
        return result
    if selection in ("nm-queue", "nm-queue-off"):
        active = effective(flags)
        enable = selection == "nm-queue"
        require((SWAP_DISPATCH in active) != enable, "swap dispatch already in requested state")
        clean = " ".join(t for t in flags.split() if t.partition("=")[0] != SWAP_DISPATCH)
        result = clean + " " + SWAP_DISPATCH + "=1" if enable else clean
        options(result)
        return result
    if selection == "turnip-restore":
        # Signed Turnip 96260cce predates CA pacing, work-loop dispatch,
        # flex manifests and every panel, coherence or route experiment.
        flex_flags = {LIVE_BO+"="+v for v in FLEX_MODES}
        drop = {SWAP_DISPATCH, *CA_PACE, NM_SANDBOX, LIVE_COH, DPU_HZ, MDSS_ROUTE, DPU_PAIR}
        clean = " ".join(LIVE_BO+"=1" if f in flex_flags else f
                         for f in flags.split() if f.partition("=")[0] not in drop)
        options(clean)
        return clean
    if selection in WS_PLUGINS:
        require(effective(flags).get(DPU_PAIR)=="3", "requires the 60 Hz nm-rate baseline")
        return flags
    raise ValueError("unknown controls selection " + selection)

def macos_plan(nm_test=None, *, controls=None, identity_hash=None):
    """Preserve options unless explicitly selected. Disabling controls only edits the menu."""
    require(sum(arg is not None for arg in (controls, nm_test, identity_hash)) <= 1,
            "separate controls, identity and NM14 runs")
    oldslot = SLOT.read_text().strip()
    flags = json.loads((OUT / "installed-options.json").read_text())["flags"]
    was_post = effective(flags).get(DPU_PAIR) == "9"
    was_tiled = effective(flags).get(HANDOFF_RETRY) == "7"
    was_gmem = effective(flags).get(HANDOFF_RETRY) == "8"
    old, installed_paths = deployment(oldslot, installed=True)
    if identity_hash is not None:
        # Keep every boot argument and every release asset. Switch slots even
        # with an identical kernel so no live ADT is overwritten in place.
        newslot = ALT if oldslot == D31 else D31
        ref = old[oldslot]
    elif nm_test is None:
        newslot = ALT if oldslot == D31 else D31
        menu_only = controls in ("nm-ubwc-off", "nm-queue-off", "nm-lease", "gk3-off", "nm-keep-off", "nm-apps-off")
        ref = (
            "96260cceca07f19bdd531eed069f0f62a289c816174a000bb2a4c0518eb8b43e"
            if controls == "turnip-restore"
            else PACKED_REF if controls == "nm-imports-off"
            else IMPORT_REF if controls == "nm-source-off"
            else VIEW_MENU[controls][2] if controls in VIEW_MENU and controls.endswith("-off")
            else FLOW_REF if controls == "nm-live-off"
            else COLOR_REF if controls == "nm-flow-off"
            else PACE_REF if controls == "nm-bgra-off"
            else BOUNDED_REF if controls == "nm-post-off"
            else SOURCE_REF if controls == "nm-bounded-off"
            else CPU8_REF if controls == "nm-ubwc-back"
            else WIFI_DESKTOP_REF if controls == "wifi-desktop"
            else CPU7_REF if controls == "cpu8-off"
            else CAPFIX_BASE_REF if controls == "nm-capfix-off"
            else M8_VERIFIED_REF if controls == "nm-gmem-off"
            else M5_REF if controls == "nm-m5"
            else (old[oldslot] if menu_only else (OUT / "candidate").read_text().strip())
        )
        if controls is not None:
            if not (controls == "nm-post" and was_post and old[oldslot] in (POST_V0_REF, POST_REF)):
                flags = control_flags(flags, controls)
            if ref == old[oldslot] and controls not in CPU_MENU:
                newslot = oldslot
    else:
        require(not {MDSS_ROUTE, LIVE_DCVS, LIVE_BO}.intersection(effective(flags)),
                "NM14 runs require a menu without live display controls")
        require(nm_test in ("compute", "graphics", "rotate", "present", "cache", "overlap", "off"), "invalid NativeMetal mode")
        newslot = oldslot
        ref = old[oldslot]
        tokens = [t for t in flags.split() if t.partition("=")[0] != NM_PROBE]
        if nm_test in ("rotate", "present", "cache", "overlap"):
            ref = (OUT / "candidate").read_text().strip()
            if ref != old[oldslot]:
                newslot = ALT if oldslot == D31 else D31
            tokens.append(NM_PROBE + {"rotate":"=3", "present":"=4", "cache":"=5", "overlap":"=6"}[nm_test])
        elif nm_test != "off":
            tokens.append(NM_PROBE + ("=2" if nm_test == "compute" else "=1"))
        flags = " ".join(tokens)
    info = json.loads((OUT / ref / "device.json").read_text())
    require(info["build"] == "26C62" and info["data_sectors"] == [265562112]
            and info["missing"] == info["prelink_stubs"] == 0, "release metadata")
    new, paths = deployment(newslot, installed=False, reference=ref, flags=flags,
                            identity_hash=identity_hash)
    if WIFI_EARLY in effective(flags):
        image = paths[newslot].read_bytes()
        require(b"GK3WIFI early desktop=" in image and b"GK3WIFI ready event" in image,
                "kernel lacks early Wi-Fi startup or radio notification")
    if controls in WS_PLUGINS:
        from desktop_addon import NM_RELEASES, _nm_a690_receipt
        from rebuild import props
        for slot, manifest, kind in ((oldslot,old,"nm-m5" if controls=="nm-ws" else "nm-ws"),
                                     (newslot,new,controls)):
            receipt = _nm_a690_receipt(NM_RELEASES / manifest[slot+".gpuaddon"])
            require(receipt and receipt["signed_executable_sha256"] == WS_PLUGINS[kind] and
                    (kind!="nm-m5" or manifest[slot]==M5_REF), "unexpected signed WS plugin transition")
        previous = paths[MENU].read_bytes().replace(Path(newslot).name.encode(), Path(oldslot).name.encode())
        # device_package.adt() supplies an independent 256-byte seed per
        # build. Check the two actual, personalized trees, including identity.
        trees = [props(files[slot+".adt"].read_bytes())
                 for files,slot in ((installed_paths,oldslot),(paths,newslot))]
        for tree in trees:
            require(len(tree["/device-tree/chosen"].pop("random-seed"))==256, "bad ADT seed")
        require(hashlib.sha256(previous).hexdigest()==old[MENU] and trees[0]==trees[1],
                "WS A/B must preserve menu and ADT properties")
    if controls in UBWC_MENU:
        require((old[oldslot] if controls=="nm-ubwc-live" else new[newslot])==CPU8_REF,
                "expected #89106 eight-core recovery image")
    if effective(flags).get(DPU_PAIR)=="6":
        require(b"DUBT rc=" in paths[newslot].read_bytes() and old[oldslot]!=ref,
                "missing one-frame trial or mismatched candidate")
    if effective(flags).get(DPU_PAIR) in ("5", "6"):
        image = paths[newslot].read_bytes()
        require(all(marker in image for marker in (b"UBP rc=", b"DUBR pre=", b"A2O busy=%u unknown=%u split=%u")),
                "missing UBWC private pack, DPU read-only gate or BO5")
    change_tile_plugin = controls in VIEW_MENU and (controls == "nm-tile" or was_tiled)
    if controls in VIEW_MENU:
        expected = VIEW_MENU[controls][2]
        require(newslot != oldslot and (ref if controls.endswith("-off") else old[oldslot]) == expected,
                "unexpected native surface baseline")
        if change_tile_plugin:
            # A layout transition must swap the signed bundle and its trust cache together.
            # The target receipt is independently checked below against the requested mode.
            from desktop_addon import NM_RELEASES, _nm_a690_receipt
            previous = _nm_a690_receipt(NM_RELEASES / old[oldslot+".gpuaddon"])
            require(previous and previous["signed_executable_sha256"] == (TILE_PLUGIN if was_tiled else LIVE_PLUGIN)
                    and was_tiled != (effective(flags).get(HANDOFF_RETRY) == "7")
                    and all(old[oldslot+s] != new[newslot+s] for s in (".gpuaddon", ".trustcache")),
                    "expected a paired M7/M8 switch")
        else:
            require(all(old[oldslot+s] == new[newslot+s] for s in (".gpuaddon", ".trustcache")),
                    "expected identical signed desktop")
    if controls in GMEM_MENU:
        from desktop_addon import NM_RELEASES, _nm_a690_receipt
        previous = _nm_a690_receipt(NM_RELEASES / old[oldslot+".gpuaddon"])
        target = _nm_a690_receipt(NM_RELEASES / new[newslot+".gpuaddon"])
        if controls == "nm-gmem":
            require(old[oldslot] == M8_VERIFIED_REF and was_tiled and not was_gmem
                    and effective(flags).get(HANDOFF_RETRY) == "8"
                    and previous and previous["signed_executable_sha256"] == CAPFIX_PLUGIN
                    and target and target["signed_executable_sha256"] == GMEM_PLUGIN,
                    "nm-gmem must start from verified #112061 M8 baseline with capfix plugin and install the signed M9+capfix plugin")
        else:
            require(was_gmem and ref == M8_VERIFIED_REF
                    and effective(flags).get(HANDOFF_RETRY) == "7"
                    and previous and previous["signed_executable_sha256"] == GMEM_PLUGIN
                    and target and target["signed_executable_sha256"] == CAPFIX_PLUGIN,
                    "nm-gmem-off must restore the verified M8 baseline and capfix plugin")
        require(newslot != oldslot and all(old[oldslot+s] != new[newslot+s] for s in (".gpuaddon", ".trustcache")),
                "expected a paired M8/M9 signed desktop switch")
    if controls in LIVE_MENU:
        from desktop_addon import NM_RELEASES, _nm_a690_receipt
        previous = _nm_a690_receipt(NM_RELEASES / old[oldslot+".gpuaddon"])
        require(newslot != oldslot and
                (old[oldslot] == FLOW_REF if controls == "nm-live" else ref == FLOW_REF) and
                previous and previous["signed_executable_sha256"] ==
                (POST_PLUGIN if controls == "nm-live" else TILE_PLUGIN if was_tiled else LIVE_PLUGIN) and
                all(old[oldslot+s] != new[newslot+s] for s in (".gpuaddon", ".trustcache")),
                "switch only between #97966 and a pinned adaptive release")
    if controls in FLOW_MENU:
        require(newslot != oldslot and (old[oldslot] == COLOR_REF if controls == "nm-flow" else ref == COLOR_REF)
                and all(old[oldslot+s] == new[newslot+s] for s in (".gpuaddon", ".trustcache")),
                "expected #97311 with the exact signed M6 plug-in")
    if controls in COLOR_MENU:
        require(newslot != oldslot and
                (old[oldslot] == PACE_REF if controls == "nm-bgra" else ref == PACE_REF)
                and all(old[oldslot+s] == new[newslot+s] for s in (".gpuaddon", ".trustcache")),
                "switch formats only against #96630 with the exact signed M6 payload")
    if controls in POST_MENU:
        require((old[oldslot] in (BOUNDED_REF, POST_V0_REF, POST_REF) if controls == "nm-post"
                 else ref == BOUNDED_REF) and newslot != oldslot,
                "expected #94930 or a known M6 handoff baseline")
        if controls == "nm-post" and old[oldslot] == POST_REF:
            image = paths[newslot].read_bytes()
            require(was_post and b"gaokun_pace\0" in image and b"gaokun_cadence\0" in image and
                    all(old[oldslot+s] == new[newslot+s] for s in (".gpuaddon",".trustcache")),
                    "expected bounded handoff and exactly the #96014 M6 payload")
    if effective(flags).get(DPU_PAIR) == "9":
        image = paths[newslot].read_bytes()
        require(b"gaokun_present\0" in image and b"CPRF off=" in image, "missing post-submit gate")
    if effective(flags).get(DPU_PAIR) in ("8", "9"):
        require(b"CSRC fast=" in paths[newslot].read_bytes(), "missing wired scanout checks")
    if effective(flags).get(DPU_PAIR) in ("7","8","9") or controls == "nm-lease":
        image = paths[newslot].read_bytes()
        require(all(marker in image for marker in (b"CIMP full=", b"COHD rc=", b"COHG rc=",
                    b"A2O busy=%u unknown=%u split=%u", b"D565 seed=", b"DRATE hz=")),
                "missing paired import admission, workers or runtime refresh")
    if APP_METAL in effective(flags):
        require(b"gk-apps\0" in paths[newslot].read_bytes(), "kernel lacks app Metal admission")
    if DISP_REP in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gk-disp-rep\0", b"GaokunDisplayReport\0")),
                "kernel lacks DCP/swap display IOReport support")
    if NVME_APST in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gk-nvme-apst\0", b"GaokunNvmeApst\0")),
                "kernel lacks NVMe APST support")
    if UNCORE_POWER in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gkpw\0", b"RscVoter init rc=%d mask=%x")),
                "kernel lacks GaokunRscVoter uncore power support")
    if GMU_BW in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gk-gmu-bw\0", b"gaokun_gmu_bw\0")),
                "kernel lacks A690 GMU BW-table support")
    if DCVS_VIDEO in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gk-dcvs-video\0", b"vcalm=%u")),
                "kernel lacks video-playback GPU DCVS UI-redraw immunity")
    if WIFI_PS in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gk-wifi-ps\0", b"GaokunWifiPs\0")),
                "kernel lacks Wi-Fi WMI STA BMPS support")
    if WIFI_CSCAN in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gk-wifi-cscan\0", b"gaokun_wifi_scan\0")),
                "kernel lacks Wi-Fi connected-scan suppression support")
    validate_fp_options(effective(flags), paths[newslot])
    if LLCC in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gk-llcc\0", b"gaokun_llcc\0")),
                "kernel lacks SC8280XP LLCC/GBIF activation support")
    if HW_CURSOR in effective(flags):
        image = paths[newslot].read_bytes()
        require(all(m in image for m in (b"gk-hw-cursor\0", b"GaokunDpuCursor\0")),
                "kernel lacks DPU hardware cursor overlay support")
        if effective(flags).get(HW_CURSOR) == "2":
            require(b"mode=diag" in image and b"VBIF ok=%u" in image,
                    "kernel lacks DPU hardware cursor read-only diagnostic mode")
    if PRESENT_KEEP in effective(flags):
        require(all(m in paths[newslot].read_bytes() for m in (b"gkp\0", b" keep=%u parks=%u")),
                "kernel lacks the persistent post-submit handoff")
    if effective(flags).get(PROFILE_KEY) == "1":
        # gk3=1 needs GaokunBootArgs.h in every listed reader of this kernel.
        require(b"gk3\0" in paths[newslot].read_bytes(), "kernel lacks the gk3 daily profile")
    if effective(flags).get(DPU_PAIR) in ("4", "5", "6", "7", "8", "9"):
        require(b"DE2 gate=" in paths[newslot].read_bytes(), "missing HX83121A runtime panel adoption")
    if effective(flags).get(LIVE_BO) in FLEX_MODES:
        from desktop_addon import NM_RELEASES, _nm_a690_receipt
        receipt = _nm_a690_receipt(NM_RELEASES / new[newslot+".gpuaddon"])
        image = paths[newslot].read_bytes()
        expected = ((GMEM_PLUGIN if controls == "nm-gmem" else
                     CAPFIX_PLUGIN if controls in ("nm-capfix", "nm-gmem-off") else
                     TILE_PLUGIN if controls == "nm-capfix-off" else
                     receipt and receipt["signed_executable_sha256"] in (TILE_PLUGIN, CAPFIX_PLUGIN) and receipt["signed_executable_sha256"] or TILE_PLUGIN)
                    if effective(flags).get(HANDOFF_RETRY) in ("7", "8") else
                    LIVE_PLUGIN if LIVE_WAKE in effective(flags) else
                    POST_PLUGIN if effective(flags).get(DPU_PAIR) == "9" else WS_PLUGINS["nm-m5"])
        require(receipt and receipt["signed_executable_sha256"] == expected and
                b"A2F m21=" in image and b"A2R lease=" in image,
                "requires the matching signed M5/M6/M7/M8 plugin and flex-capable kernel")
        if SWAP_DISPATCH in effective(flags):
            require(b"gkq\0" in image and b"WSQ on=" in image and b"WSQ delayUs=" in image,
                    "requires a work-loop dispatch kernel")
        if effective(flags)[LIVE_BO] in ("4","5"):
            require(b"A2O on=" in image and b"A2O busy=" in image,
                    "requires isolated idle-frame maintenance")
        if effective(flags)[LIVE_BO] in ("3","4","5"):
            require(b"A2W pub=" in image, "requires per-pass WCOMB frame checks")
    if controls in (*VIEW_MENU,*LIVE_MENU,*FLOW_MENU,*COLOR_MENU,*POST_MENU,*IMPORT_MENU,*UBWC_MENU,"nm-ubwc","nm-ubwc-off","nm-queue") or controls in WS_PLUGINS:
        image=paths[newslot].read_bytes()
        require(all(s in image for s in (b"gaokun_hz\0",b"DFQ posts=",b"DRATE hz=")) and
                {"gaokun-touch-geni=1","gaokun-touch-spi=1"}.issubset(flags.split()),
                "requires live refresh, asynchronous scanout and working SPI")
    if newslot == oldslot:
        require(len(old)==len(new)==9 and old.keys()==new.keys()
                and all(old[k]==new[k] for k in old if k!=MENU)
                and old[MENU]!=new[MENU], "expected a menu-only change")
        return old, new, paths, [], [], newslot, flags
    suffixes = ("", ".adt", ".vroot", ".gpuaddon", ".trustcache")
    removed = [oldslot+s for s in suffixes]
    added = [newslot+s for s in suffixes]
    if identity_hash is not None:
        require(old[oldslot] == ref and old[oldslot+".adt"] != new[newslot+".adt"],
                "identity transition must only change the ADT")
        previous = paths[MENU].read_bytes().replace(Path(newslot).name.encode(), Path(oldslot).name.encode())
        require(hashlib.sha256(previous).hexdigest() == old[MENU], "identity changed menu options")
    else:
        require(old[oldslot] != ref or
                (controls in CPU_MENU and old[oldslot+".adt"] != new[newslot+".adt"]),
                "expected a different kernel or CPU topology")
    gpu_switch = (change_tile_plugin or controls in ("nm-capfix", "nm-capfix-off", "turnip-restore", *GMEM_MENU, *WS_PLUGINS, *POST_MENU, *LIVE_MENU)
                  or (was_post
                      and controls in ("nm-bounded-off", "nm-source-off", "nm-imports-off",
                                       "cpu8-off", "nm-ubwc-back", "wifi-desktop")))
    require(len(old)==len(new)==9 and set(old)-set(new)==set(removed)
            and set(new)-set(old)==set(added)
            and new[newslot]==ref and all(new[k]==old[k] for k in set(old)&set(new)-{MENU})
            and new[newslot+".vroot"]==old[oldslot+".vroot"]
            and (gpu_switch or all(new[newslot+s]==old[oldslot+s] for s in suffixes[3:])),
            "mac-update only switches kernel/ADT, keeping the release assets")
    return old, new, paths, removed, added, newslot, flags


def macos_deploy(ssh_cmd, run_root, *, nm_test=None, controls=None, identity=None):
    import fcntl
    with (OUT / "mac-update.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return _macos_deploy(ssh_cmd, run_root, nm_test, controls, identity)


def _macos_deploy(ssh_cmd, run_root, nm_test, controls, identity):
    """Switch via FSKit after validating the complete installed and proposed manifests."""
    saved = json.loads((OUT / "installed-options.json").read_text())
    require(identity in (None, "apply", "restore"), "unknown identity mode")
    identity_hash = None
    if identity == "apply":
        import device_identity
        require(not saved.get("identity_sha256"), "identity already installed")
        original, _ = package(installed=True)
        identity_hash = device_identity.prepare((original / (D31 + ".adt")).read_bytes())
    elif identity == "restore":
        require(saved.get("identity_sha256"), "no identity to restore")
        identity_hash = ""
    old, new, paths, removed, added, newslot, flags = macos_plan(
        nm_test, controls=controls, identity_hash=identity_hash)
    if identity_hash is None:
        identity_hash = saved.get("identity_sha256")
    ref = new[newslot]
    macos_write(ssh_cmd, run_root, old, new, paths, removed, added)
    settings = dict(sha256=ref, flags=flags)
    if identity_hash:
        settings["identity_sha256"] = identity_hash
    for path,value in ((OUT/"installed",ref),(SLOT,newslot),
                       (OUT/"installed-options.json",json.dumps(settings))):
        tmpfile=path.with_suffix(".new")
        tmpfile.write_text(value+"\n")
        tmpfile.replace(path)


ADSP_TRIAL = "EFI/UniXNU/Payloads/AdspTrial.efi"


def check_adsp_trial(image, old, new, paths, removed, added):
    """One optional app beside the existing RW2 slot, never a shared driver."""
    import efi_pair
    installing = ADSP_TRIAL in added
    require(not (removed if installing else added), "ADSP changes one direction only")
    with_app, plain = (new, old) if installing else (old, new)
    suffixes = ("", ".adt", ".vroot", ".gpuaddon", ".trustcache")
    trial = {"EFI/UniXNU/Payloads/kernel-rw2.macho" + suffix for suffix in suffixes}
    delta = set(added if installing else removed)
    require(delta in ({ADSP_TRIAL}, trial | {ADSP_TRIAL}) and
            with_app.keys() - plain.keys() == delta and plain.keys() <= with_app.keys()
            and all(with_app[k] == plain[k] for k in plain if k != MENU), "ADSP payload drift")
    require(trial <= with_app.keys() and digest(image) == with_app[ADSP_TRIAL]
            and efi_pair.subsystem(image.read_bytes()) == 10, "expected complete RW2 and its ARM64 EFI app")
    cfg = tomllib.loads(paths[MENU].read_text())
    entries = cfg["entry"]
    require(len(entries) == (2 if installing else 1) and cfg["boot"]["default"] == entries[0]["id"]
            and entries[-1]["type"] == "xnu"
            and re.fullmatch(r"Payloads/kernel-(?:d3[12]|rw[013-9])\.macho", entries[-1]["path"])
            and all("EFI/UniXNU/"+entries[-1]["path"]+suffix in plain for suffix in suffixes),
            "keep an intact independent XNU fallback")
    if installing:
        test = entries[0]
        require(test["type"] == "efi" and test["path"] == "Payloads/AdspTrial.efi"
                and set(test) == {"id", "title", "type", "path", "args"}
                and not any(x in test["args"] for x in ("gk-adsp-pre", "gk-slpi-pre", "gk-nsp0-pre", "gaokun-bt-", "gaokun-video=")),
                "invalid ADSP trial menu")


def macos_write(ssh_cmd, run_root, old, new, paths, removed, added, *, adsp_trial=None):
    """Stage to user tmp. Check both FATs and re-mount before switching the menu."""
    import tarfile
    # Validate every interpolated path before starting SSH. In particular,
    # an omitted loader or a typo in removed must never reach the rm loop.
    macos_manifest(old)
    macos_manifest(new)
    require(MENU in old and MENU in new and new[MENU] != old[MENU], "missing menu switch")
    if adsp_trial is not None:
        check_adsp_trial(adsp_trial, old, new, paths, removed, added)
    for group, expected in ((added, new.keys() - old.keys()), (removed, old.keys() - new.keys())):
        require(len(group) == len(expected) and set(group) == expected, "slot manifest mismatch")
        if group and adsp_trial is None:
            stem = group[0].partition(".macho")[0] + ".macho"
            require(re.fullmatch(r"EFI/UniXNU/Payloads/kernel-(?:d3[12]|rw[0-9])\.macho", stem)
                    and expected == {stem+x for x in ("", ".adt", ".vroot", ".gpuaddon", ".trustcache")},
                    "unsafe staged slot")
    require(all(old[k] == new[k] for k in (old.keys() & new.keys()) - {MENU}), "live payload change")
    require(all(k in paths and digest(paths[k]) == new[k] for k in added+[MENU]), "local file drift")
    stage = sp.check_output(ssh_cmd+["umask 077; mktemp -d /private/tmp/gk3-stage.XXXXXXXX"],
                            text=True, timeout=15).strip()
    require(re.fullmatch(r"/private/tmp/gk3-stage\.[A-Za-z0-9]{8}",stage),"stage")
    uploads=added+[MENU]
    try:
        # Fixed numeric members. No root tar extraction, no shell-supplied filenames.
        size=sum(paths[k].stat().st_size for k in uploads)
        with sp.Popen(ssh_cmd+["umask 077; cd "+stage+" && tar -xf -"],stdin=sp.PIPE) as proc:
            with proc.stdin, tarfile.open(mode="w|",fileobj=proc.stdin,bufsize=1<<20) as tf:
                for i,k in enumerate(uploads):
                    meta=tarfile.TarInfo(str(i))
                    meta.size=paths[k].stat().st_size
                    meta.mode=0o600
                    with paths[k].open("rb") as f:
                        tf.addfile(meta,f)
            require(proc.wait(timeout=60)==0,"macOS transfer")
        def verify(table):
            return "(cd \"$dir\" && shasum -a 256 -c - <<'GK3'\n"+macos_manifest(table)+"GK3\n)\n"
        def mount(readonly=False):
            return ('mount -F -t msdos -o '+('rdonly' if readonly else 'rw')+
                    ',nobrowse,noexec,nosuid,nodev "$dev" "$dir"\n'
                    'mount | grep -F "$dev on $dir " | grep -q fskit\n')
        close = 'umount "$dir"\nchain\n'
        staged = {str(i):new[k] for i,k in enumerate(uploads)}
        tmp = MENU+".incoming"
        script = MACOS_ESP_GUARD + mount(True)+verify(old)+close
        script += f'''(cd "{stage}" && shasum -a 256 -c - <<'GK3'
{macos_manifest(staged)}GK3
)
'''
        script += mount()+verify(old)+'set -C\n'
        for i,k in enumerate(added+[tmp]):
            script += f'test ! -e "$dir/{k}"\ntest -f "{stage}/{i}"\ntest ! -L "{stage}/{i}"\n'
        script += f'''test "$(df -k "$dir" | tail -1 | awk '{{print $4}}')" -gt {size//1024+1024}
'''
        for i,k in enumerate(added+[tmp]):
            script += f'cat "{stage}/{i}" > "$dir/{k}"\n'
        # Do not replace the old menu until both payload and incoming menu
        # have survived a clean unmount and readback from a fresh FSKit mount.
        check_new={k:new[k] for k in added}
        check_new[tmp]=new[MENU]
        script += 'sync\n'+close+mount()+verify(check_new)+verify({MENU:old[MENU]})
        script += f'mv -f "$dir/{tmp}" "$dir/{MENU}"\nsync\n'+close
        script += mount(True)+verify(new)+close
        # Old files still exist until the new menu and payload verified.
        if removed:
            script += mount()+verify({MENU:new[MENU],**{k:old[k] for k in removed}})
            for k in removed:
                script += f'rm "$dir/{k}"\n'
            script += 'sync\n'+close
        run_root(script)
        run_root(MACOS_ESP_GUARD+mount(True)+verify(new)+close+
                 f'echo "{len(new)}/{len(new)} FSKit p5 unmounted. No reboot."')
    finally:
        sp.run(ssh_cmd+["cd "+stage+" && rm -f 0 1 2 3 4 5 6 && cd / && rmdir "+stage],
               check=True,timeout=30)


def sudo_password():
    env_pw = os.environ.get("GK3_UBUNTU_PASS")
    if env_pw:
        return (env_pw.rstrip("\r\n") + "\n").encode()
    from paths import runtime_dir
    default_pw = runtime_dir("ssh") / "ubuntu-sudo-pass"
    if not default_pw.is_file() and (R / ".local/ubuntu-sudo-pass").is_file():
        default_pw = R / ".local/ubuntu-sudo-pass"
    pw_file = Path(os.environ.get("GK3_UBUNTU_PASS_FILE", str(default_pw)))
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
    from paths import runtime_dir
    out = runtime_dir("journal")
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


def deployment(slot, *, installed, reference=None, flags="", identity_hash=None):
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
        validate_mp_update(effective(flags))
    root, m = package(installed=installed, reference=reference)
    require(effective(flags).get("gaokun-usb-store", "0") == "0",
            "export USB trial menus to removable media with esp_export.py")
    validate_gpu_options(effective(flags), root / D31)
    validate_fp_options(effective(flags), root / D31)
    validate_video_options(effective(flags), root / D31)
    keyboard = effective(flags).get(OSK)
    for key, marker in ((GPU_PREFLIGHT,b"PF take="), (SE6_PROBE,b"SPI6 end="),
                        (NM_PROBE,b"NM14 end="),
                        (DPU_HZ,b"DPU3 end="),
                        (MDSS_ROUTE,b"DPU5 end="),
                        (LIVE_DCVS,b"NMT n="),
                        (LIVE_BO,b"A2B req="),
                        (LIVE_COH,b"COH on="),
                        (NM_SANDBOX,b"nm_a690_m3\0"),
                        (ESP_RW,b"MAC27EFI rw=1 journal=protected"),
                        (TOUCH_12M,b"GaokunTouchSpiHz"),
                        (EC_INFO,b"GaokunBatteryTempValid"),
                        (TOUCH_GENI,b"GaokunTouchTransport"),
                        (TOUCH_SYNC,b"GaokunTouchTimedScans"),
                        (TOUCH_SPI,b"GK3Touch: SPI fallback to I2C"),
                        (TOUCH_IDLE,b"GaokunTouchIdleState"),
                        (IMPORT_UNLOCK,b"impOff=%u/%u"),
                        (TOUCH_FHOP,b"GaokunTouchFhopEnabled"),
                        (TOUCH_IRQ,b"GaokunTouchIrqMode"),
                        (PAR_PERPROC,b"busy=%u pp=%u"),
                        (WARM_RATE,b"warm=%u"),
                        (AUTO_DRR,b"GaokunAutoDrr\0")):
        if key in effective(flags):
            image = (root / D31).read_bytes()
            require(key.encode()+b"\0" in image and marker in image, "selected image lacks " + key)
            if key == LIVE_BO and effective(flags)[key] == "5":
                require(b"A2O busy=%u unknown=%u split=%u" in image and b"WSQ on=" in image,
                        "requires parallel frame imports on a work-loop kernel")
            if key == LIVE_DCVS:
                require(all(b in image for b in (b"NMT lock=", b"DCVS state=", b"DCVS retire=")),
                        "image lacks live DCVS or shutdown path")
            if key == NM_PROBE and effective(flags)[key] == "2":
                require(b"NM14 compute trial=" in image, "image predates compute-only NM14")
            if key == NM_PROBE and effective(flags)[key] in ("4", "5", "6"):
                require(b"NML armed=" in image and b"NML ok=" in image,
                        "image lacks live NativeMetal rotation")
                if effective(flags)[key] in ("5", "6"):
                    require(b"NMC gpu=" in image, "image lacks parallel scanout maintenance")
                if effective(flags)[key] == "6":
                    require(b"NMW n=" in image, "image lacks unlocked rotation waits")
            if key == NM_PROBE and effective(flags)[key] == "3":
                require(b"NMR begin trial=" in image and b"NMR end=" in image,
                        "image predates full-size rotation")
    folder = OUT / m[D31]
    if FLAT_RUNS in effective(flags):
        require(FLAT_RUNS.encode() + b"\0" in (root / D31).read_bytes(),
                "selected image lacks RGhA flat runs")
    if WIFI_PROBE in effective(flags):
        image = (root / D31).read_bytes()
        require(
            WIFI_PROBE.encode() + b"\0" in image and b"WIFI1 end=" in image
            and b"WIFI1 bhi=" in image,
            "selected image lacks Wi-Fi W1",
        )
        if effective(flags)[WIFI_PROBE] == "3":
            require(b"W2SMMU end=" in image, "selected image lacks Wi-Fi W2-Live SMMU")
        if effective(flags)[WIFI_PROBE] == "4":
            require(b"W3MHI end=" in image, "selected image lacks Wi-Fi W3 MHI boot")
            for key in (WIFI_PAGING, WIFI_TAIL):
                if key in effective(flags):
                    require(key.encode() + b"\0" in image and b"W3PG mode=" in image
                            and b"W3MHI end=fw-policy" in image, "selected image lacks W3 paging policy")
            if effective(flags).get(WIFI_TAIL) == "3":
                require(b"W6 policy PHDR14+15 rw=" in image and b"W4PG ro=" in image,
                        "selected image lacks W6 mode 5")
            if effective(flags).get(WIFI_TAIL) == "2":
                require(b"W4 policy PHDR14+tail8 rw=" in image and b"W4PG ro=" in image,
                        "selected image lacks W4 mode 4")
    for key, marker in (("wifi-ui", b"W6U if="), ("w6-burst", b"W6H mhi=")):
        if key in effective(flags):
            require(key.encode() + b"\0" in image and marker in image,
                    "selected image lacks " + key)
    if effective(flags).get(WIFI_DP) == "4":
        require(b"W6N p=" in (root / D31).read_bytes() and b"W6I ip=" in (root / D31).read_bytes(),
                "selected image lacks w6=4")
    if effective(flags).get(WIFI_DP) in ("3", "4"):
        require(b" m4=%u/%u/%u/%u/%u k=" in (root / D31).read_bytes(),
                "selected image lacks w6=3")
    if effective(flags).get(WIFI_DP) in ("2", "3", "4"):
        require(b" m2=%u/%u/%u/%u/%u m3=" in (root / D31).read_bytes(),
                "selected image lacks w6=2")
    for key, tag in ((WIFI_IPCR,b"IPCR end="),(WIFI_QMI,b"W4 step="), (WIFI_W5,b"W5A state="),
                     (WIFI_JOIN,b"JOIN p="), (WIFI_DP,b"HTT dbs="),
                     (USBC_PORTS,b"XPORT c="),(USBC_RESET,b"XPORT c=")):
        if key in effective(flags):
            image = (root / D31).read_bytes()
            require(key.encode()+b"\0" in image and tag in image,
                    "selected image lacks live support for " + key)
    if BT_SURVEY in effective(flags):
        image = (root / D31).read_bytes()
        require(BT_SURVEY.encode()+b"\0" in image and b"BT0 ok=" in image
                and b"clk=0 halt=%x" in image, "selected image lacks BT survey")
    if USBC_SURVEY in effective(flags):
        image = (root / D31).read_bytes()
        require(USBC_SURVEY.encode()+b"\0" in image and b"USBC %s=0 map=0" in image
                and b"clk=0 mask=%x" in image, "selected image lacks USBC survey")
    if GPU_CACHE in effective(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_CACHE.encode() + b"\0" in image and b"A2B req=" in image
            and b"A2B acqKiB=" in image,
            "selected image lacks A2b cache controls",
        )
    if GPU_DCVS in effective(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_DCVS.encode() + b"\0" in image and b"DCVS state=" in image
            and b"DCVS retire=" in image,
            "selected image lacks DCVS and shutdown retirement",
        )
    if GPU_STATS in effective(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_STATS.encode() + b"\0" in image and b"A1 xo=" in image,
            "selected image predates A1 GPU telemetry",
        )
    if DISPLAY_IRQ in effective(flags):
        image = (root / D31).read_bytes()
        require(
            DISPLAY_IRQ.encode() + b"\0" in image and b"panelArms=" in image and b"panelGate=" in image
            and b"hardware display wake unavailable" not in image,
            "selected image lacks the D39 display IRQ path",
        )
    if GPU_FENCE in effective(flags):
        image = (root / D31).read_bytes()
        require(
            GPU_FENCE.encode() + b"\0" in image and b"A2 hit=" in image,
            "selected image predates A2a fence rechecks",
        )
    if OSK_LOGIN in effective(flags):
        import desktop_addon
        require((folder / "Release.trustcache").is_file(),
                "LoginWindow preferences require the release helper")
        desktop_addon.validate(folder / "Desktop.gpuaddon", folder / "Desktop.trustcache",
                               folder / "Release.trustcache", require_shim=True)
    if OSK_LOCK in effective(flags):
        image = (root / D31).read_bytes()
        require(
            OSK_LOCK.encode() + b"\0" in image
            and bytes.fromhex(osk.UUID_EXE) in image
            and b"gaokun-osk-lock=\0" in (folder / osk.EXE).read_bytes(),
            "image lacks lock handling or the #7829 exact replacement check",
        )
    if OSK_FIX in effective(flags):
        require(
            OSK_FIX.encode() + b"\0" in (root / D31).read_bytes(),
            "image lacks the #7713 OSK repair",
        )
    if keyboard in ("1", "2"):
        require(
            (folder / osk.TRUST).is_file() and osk.MARKER in (root / D31).read_bytes(),
            "selected image lacks native OSK",
        )
    if requires_mp_probe(effective(flags)):
        image = (root / D31).read_bytes()
        require(
            b"cover isolated=1 stage=4 host=0" in image
            and all(x.encode() + b"\0" in image for x in MP_SWITCHES),
            "selected image predates isolated MP and WC allocation",
        )
        if MP_CHECK in effective(flags):
            require(
                MP_CHECK.encode() + b"\0" in image
                and all(
                    marker in image
                    for marker in (b"MPAUDIT active=", b"MPTEST db=", b"MPGATE host=")
                ),
                "selected image lacks the MP route and No-Op guard",
            )
        if MP_CB in effective(flags):
            require(
                MP_CB.encode() + b"\0" in image
                and all(
                    marker in image
                    for marker in (b"MPCBA cb=", b"MPCBPOST cb=", b"MPCBLIVE enabled=")
                ),
                "selected image lacks the MP context guard",
            )
        if MP_S2 in effective(flags):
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
        if MP_AUDIT in effective(flags):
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
        if MP_PROOF in effective(flags):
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
        if MP_POOL in effective(flags):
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
    if PMAP_SLICE in effective(flags):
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
    eff = effective(flags)
    if args.get(DPU_PAIR) in ("8", "9") and args.get(PMAP_SLICE) == "1":
        require(b"gkcp\0" in (root / D31).read_bytes()
                and args.pop("offline-legacy-cpu-present", None) == "1",
                "bounded removal requires the compact retirement key")
        args["gkcp"] = "1"
    if any(k in eff for k in (CA_8BIT, HANDOFF_RETRY, EPSS_RETRY)):
        image = (root / D31).read_bytes()
        markers = [b"gkpf\0", b"gaokun_pace\0"]
        if CA_8BIT in args:
            markers.extend((b"ca-fb-8bit\0", b"fb8=%u bgra=%u"))
        if HANDOFF_RETRY in args:
            markers.extend((b"gkh\0", b"resume=%u overlap=%u hold=%u abort=%u"))
        if EPSS_RETRY in eff:
            markers.extend((b"gke\0", b"GK3EPSS: probe="))
        if LIVE_WAKE in args:
            markers.extend((b"gkl\0", b"sampled=%u wb16=%u wc16=%u misc16=%u split16=%u"))
        retry = int(args.get(HANDOFF_RETRY, "0"))
        if retry >= 2:
            markers.append(b"views=%u kept=%u lost=%u")
        if retry >= 3:
            markers.append(b"sync=%u drift=%u paid=%u old=%u seen=%u")
        if retry >= 4:
            markers.append(b"guard=%u retry=%u saved=%u")
        if retry >= 5:
            markers.append(b"blit=%u test=%u rot=%u quant=%u bad=%u")
        if retry >= 6:
            markers.append(b"firstmap=%u")
        if retry >= 7:
            markers.append(b" tile=%u")
        require(all(m in image for m in markers) and args.pop("gaokun-present-fence", None) == "1",
                "missing compact source gate, handoff policy or EPSS retry")
        args["gkpf"] = "1"
    freq_override = options(flags).get(CPUFREQ)
    if freq_override is not None:
        args.pop("gaokun3-cpufreq", None)
    cpu_mode = args.get(CPU8)
    if cpu_mode:
        image = (root / D31).read_bytes()
        had_freq = args.pop("gaokun3-cpufreq", None) == "1" or args.get(CPUFREQ) in ("1", "2")
        require(all(marker in image for marker in
                    (b"gk8\0", b"gkfq\0", b"GK3C8: mode=", b"GK3C8: release=", b"GK3C8: online="))
                and args.get("cpus") in ("7", "8")
                and had_freq,
                "CPU8 needs the guarded mainline kernel")
        args[CPUFREQ] = freq_override or "1"
        if cpu_mode == "2":
            args["cpus"] = "8"
    ath = args.get(WIFI_PROBE) == "5"
    if ath:
        require(b"ATH end=" in (root / D31).read_bytes(), "missing ath11k radio")
        services.validate(folder, root / D31)
        if not installed:
            services.check_installed_services(folder)
        args["exec-stand-in"] = "/Library/Gaokun3/unixnu-absentd"
    if args.get(DPU_HZ) == "120":
        args["vsync"] = "120"
        if ath:
            args.pop("gaokun-usb-survey", None)
    if eff.get(SWAP_DISPATCH) == "1":
        args.pop("gaokun-usb-survey", None)
    if any(args.get(k) == "1" for k in CA_PACE):
        args.pop("gaokun-usb-survey", None)
        args.pop("gaokun-timer-check", None)
    if eff.get(NM_PROBE) == "6" and eff.get(DISPLAY_IRQ) == "1":
        require(args.pop("gaokun-wc-budget", None) == "1" and
                b"WC budget sharedMiB=" in (root / D31).read_bytes(),
                "IRQ comparison requires the adaptive WC pool")
    if eff.get(PROFILE_KEY) == "1":
        for key in PROFILE_BASE:
            if args.get(key) == PROFILE[key]:
                args.pop(key)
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
    if keyboard == "1" or ath:
        trust = service_trust(folder, effective(flags))
        sources[slot + ".trustcache"] = trust
        m = dict(m)
        m[D31 + ".trustcache"] = digest(trust)
    from paths import runtime_dir
    backup = runtime_dir("backups") / (
        "Native-"
        + m[D31][:16]
        + "-"
        + slot.split("/")[-1]
        + ("-ath11k" if ath else "-osk" if keyboard == "1" else "")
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
    # Apply after package validation and backup. The immutable D30 baseline
    # and all existing package manifests remain usable for exact rollback.
    if identity_hash is None and state.exists():
        identity_hash = json.loads(state.read_text()).get("identity_sha256")
    if cpu_mode == "2":
        import device_identity
        full = _expand_cpu8_adt(sources[slot + ".adt"].read_bytes())
        sources[slot + ".adt"] = device_identity.store(
            device_identity.DIR / (hashlib.sha256(full).hexdigest() + ".adt"), full)
    if identity_hash:
        import device_identity
        sources[slot + ".adt"] = device_identity.overlay(sources[slot + ".adt"], identity_hash)
    hashes = {**COMMON, **{n: digest(path) for n, path in sources.items()}}
    return hashes, sources


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip")
    parser.add_argument("--visor", action="store_true",
                        help="Include the volume-local UniXNU BLS entry on update or require it on verify")
    trial = parser.add_mutually_exclusive_group()
    trial.add_argument("--identity", choices=("apply", "restore"),
                       help="mac-update: apply private SN/MLB/ROM or restore the stock ADT")
    trial.add_argument("--nm-test", choices=("compute", "graphics", "rotate", "present", "cache", "overlap", "off"),
                        help="mac-update: rotate/present/cache/overlap select the candidate, compute/graphics/off edit only the menu")
    trial.add_argument("--controls", choices=("gk3", "gk3-off", "nm-pt", "nm-pt-off", "nm-apps", "nm-apps-off", "nm-keep", "nm-keep-off", "nm-capfix", "nm-capfix-off", *GMEM_MENU, *BOUNDED_MENU, *POST_MENU, *COLOR_MENU, *FLOW_MENU, *LIVE_MENU, *VIEW_MENU,
                       "wifi-early", "wifi-desktop", *CPU_MENU, *UBWC_MENU, *IMPORT_MENU, *WS_PLUGINS,
                       "nm-ubwc", "nm-ubwc-off", "nm-queue", "nm-queue-off", "turnip-restore"),
                       help="gk3 applies the GaokunProfile.def defaults; gk3-off writes them back as literal tokens")
    parser.add_argument("--wifi-scan", type=Path, help="Private journal summary for first w6=2/3/4 update")
    restore = parser.add_mutually_exclusive_group()
    restore.add_argument("--restore-cpu8", action="store_true",
                         help="restore #89106 RGB565 after the one-frame UBWC trial")
    restore.add_argument("--restore-cpu7", action="store_true",
                         help="Ubuntu recovery: restore #86393 after the CPU8 trial")
    restore.add_argument(
        "--restore-m5", action="store_true",
        help="Ubuntu recovery: restore #63426 from the 0042 trial with the same menu options",
    )
    restore.add_argument(
        "--restore-turnip", action="store_true",
        help="Ubuntu recovery for 26C62: reuse the pinned mac-update turnip-restore plan",
    )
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
        choices=("preflight", "single", "verify", "logs", "update", "mac-esp-test", "mac-update"),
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
    require(args.identity is None or args.mode == "mac-update", "--identity needs mac-update")
    require(args.nm_test is None or args.mode == "mac-update", "--nm-test needs mac-update")
    require(args.controls is None or args.mode == "mac-update", "--controls needs mac-update")
    require(not args.visor or args.mode in ("preflight", "update", "verify"),
            "Visor requires preflight, update or verify")
    options(args.boot_args)
    ip = args.ip
    require(
        not (
            args.variant
            or args.restore_cpu7 or args.restore_cpu8
            or args.restore_turnip
            or args.restore_m5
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
    if args.mode in ("mac-esp-test","mac-update"):
        from ipaddress import IPv4Address
        target = str(IPv4Address(ip))
        from paths import runtime_dir
        ssh_dir = runtime_dir("ssh")
        known = ssh_dir / "gaokun-macos-known_hosts"
        if not known.is_file() and (R / ".local/ssh/gaokun-macos-known_hosts").is_file():
            known = R / ".local/ssh/gaokun-macos-known_hosts"
        require(known.is_file(), f"pin the tablet macOS host key at {ssh_dir / 'gaokun-macos-known_hosts'}")
        cmd = ["ssh", "-o", f"UserKnownHostsFile={known}",
               "-o", "ControlMaster=auto", "-o", "ControlPersist=180",
               "-o", f"ControlPath={ssh_dir / 'macos-spi-%C'}",
               "-o", "StrictHostKeyChecking=yes", "-o", "ForwardAgent=no",
               "-o", "ClearAllForwardings=yes", "-o", "ConnectTimeout=7",
               "-o", "HostKeyAlgorithms=ssh-ed25519"]
        def run_root(script):
            sp.run(cmd+["-t",f"cool@{target}",shlex.join(["sudo","--","/bin/sh","-c",script])],
                   check=True)
        if args.mode == "mac-update":
            macos_deploy(cmd+["-T",f"cool@{target}"],run_root,nm_test=args.nm_test,
                         controls=args.controls,identity=args.identity)
        else:
            run_root(macos_esp_test())
        return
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
                    str(R / "tools/_lib/journal.py"),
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
    if args.restore_turnip or args.restore_m5 or args.restore_cpu7 or args.restore_cpu8:
        require(not args.boot_args and not args.wifi_scan and not args.visor,
                "desktop recovery preserves the installed release options")
        control = "nm-ubwc-back" if args.restore_cpu8 else "cpu8-off" if args.restore_cpu7 else "nm-m5" if args.restore_m5 else "turnip-restore"
        planned, new, files, _, _, slot, args.boot_args = macos_plan(controls=control)
        require(planned == old, "active release changed during recovery planning")
    elif args.mode == "update":
        slot = ALT if slot == D31 else D31
        ref = None
        if args.variant:
            marker = (
                "candidate" if args.variant == "stable" else "candidate-" + args.variant
            )
            ref = (OUT / marker).read_text().strip()
        if any((args.restore_d37, args.restore_d363, args.restore_d361, args.restore_d343,
                args.restore_d342, args.restore_d341, args.restore_d34, args.restore_d334,
                args.restore_desktop)):
            raise SystemExit("historical D31..D37 restore flags are retired in this clean repo; deploy a built candidate or use --variant")
        ref = ref or (OUT / "candidate").read_text().strip()
        # Reusing this exact payload only requires an atomic menu switch.
        if ref == (OUT / "installed").read_text().strip() and (
            old[SLOT.read_text().strip() + ".trustcache"]
            == digest(
                OUT
                / ref
                / (
                    services.TRUST if options(args.boot_args).get(WIFI_PROBE) == "5" else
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
    marker = OUT / "installed-options.json"
    saved = json.loads(marker.read_text()) if marker.exists() else {}
    join = prepare_join(old, new, saved, args.boot_args, args.wifi_scan)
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
                if n == JOIN_FILE:
                    require(join is not None and len(join) == 4096, "missing join input")
                    sp.run(ssh(ip) + [GUARD + f"umask 077; set -C; cat > {stage}/{i}"],
                           input=join, timeout=20, check=True)
                    join = None
                    continue
                with files[n].open("rb") as f:
                    sp.run(
                        ssh(ip) + [GUARD + f"umask 077; set -C; cat > {stage}/{i}"],
                        stdin=f,
                        timeout=240,
                        check=True,
                    )
        supported = []
        if uploads:
            metadata = OUT / new[slot] / "device.json"
            info = json.loads(metadata.read_text()) if metadata.exists() else {}
            require(info.get("sha256", new[slot]) == new[slot], "kernel metadata mismatch")
            supported = info.get("data_sectors", [67108864])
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
                supported,
                args.visor,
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
                settings = {"sha256": new[slot], "flags": args.boot_args}
                if saved.get("identity_sha256"):
                    settings["identity_sha256"] = saved["identity_sha256"]
                if JOIN_FILE in new:
                    settings["join_sha256"] = new[JOIN_FILE]
                tmp.write_text(json.dumps(settings) + "\n")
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
