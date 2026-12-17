"""Compare the p12 GPU profile or sample public clock and bandwidth status under load."""

import argparse
import getpass
import json
import os
import shlex
import subprocess as sp

from probe import GUARD, ssh
from stack import R

TREE = r"""
from pathlib import Path
import json,struct
dt=Path('/sys/firmware/devicetree/base')
def ints(p):
    b=p.read_bytes()
    return list(struct.unpack('>'+str(len(b)//4)+'I', b))
def read(node):
    out={}
    for k in ['compatible','reg-names','interrupt-names','power-domain-names','interconnect-names','clock-names','firmware-name']:
        if (node/k).exists():out[k]=(node/k).read_bytes().rstrip(b'\x00').decode().split('\x00')
    for k in ['reg','interrupts','iommus','phandle','clocks','qcom,drv-id','qcom,tcs-config','qcom,tcs-offset','power-domains','interconnects','memory-region','qcom,gmu']:
        if (node/k).exists():out[k]=ints(node/k)
    if (node/'opp-table').exists():
        out['opp']=[]
        for pt in sorted((node/'opp-table').glob('opp-*')):
            if (pt/'status').exists() and (pt/'status').read_bytes().startswith(b'disabled'):continue
            out['opp'].append([int.from_bytes((pt/k).read_bytes(),'big') if (pt/k).exists() else 0 for k in ['opp-hz','opp-level','opp-peak-kBps','qcom,opp-acd-level']])
        out['opp'].sort()
    out['dma_coherent']=(node/'dma-coherent').exists()
    return out
paths=['soc@0/'+x for x in ('gpu@3d00000','gpu@3d00000/zap-shader','gmu@3d6a000','clock-controller@3d90000','iommu@3da0000','rsc@18200000')]+['reserved-memory/gpu-mem@8bf00000','reserved-memory/cmd-db-region@80860000']
out={k:read(dt/k) for k in paths}
out['freq_hz']=list(map(int,Path('/sys/class/devfreq/3d00000.gpu/available_frequencies').read_text().strip().split()))
out['kernel']=Path('/proc/sys/kernel/osrelease').read_text().strip()
print(json.dumps(out))
"""
SELECT = r"""import json,re
out={}
for line in open('/sys/kernel/debug/cmd-db'):
    m=re.search(r'0x([a-fA-F0-9]+):\s+(cx\.lvl|mx\.lvl|gmxc\.lvl|gfx\.lvl|SH0|MC0|ACV|CN0|SN0|SN4|CE0)\s+\[([0-9a-fA-F ]*)\]', line)
    if m:
        name=m[2]
        if name in out:raise RuntimeError('ambiguous entry')
        out[name]={'address':int(m[1],16),'aux_hex':bytes.fromhex(m[3]).hex()}
if not {'cx.lvl','mx.lvl','gfx.lvl','ACV','SH0','MC0','CN0','SN0','SN4','CE0'}.issubset(out):raise SystemExit('incomplete cmd-db selection: '+str(sorted(out)))
print(json.dumps(out))
"""


# Linux arm64 UAPI. DRM_IOWR(0x40, struct drm_msm_param), drm-uapi/msm_drm.h
QUERY = r"""
import fcntl,json,os,struct
fd=os.open('/dev/dri/renderD128',os.O_RDWR|os.O_CLOEXEC)
def param(key):
    p=bytearray(struct.pack('<IIQII',0x10,key,0,0,0))
    fcntl.ioctl(fd,0xc0186440,p,True)
    return struct.unpack_from('<Q',p,8)[0]
out={name:param(k) for name,k in [('chip_id',3),('gmem_bytes',2),('gmem_base',6),
    ('highest_bank_bit',16),('ubwc_swizzle',18),('macrotile_mode',19),('uche_trap_base',20)]}
os.close(fd)
if out['chip_id'] & 0xffffffff != 0x06090000: raise ValueError('wrong GPU')
print(json.dumps(out))
"""


def query(ip):
    values = json.loads(
        sp.check_output(
            ssh(ip) + [GUARD + "python3 -I -"], input=QUERY.encode(), timeout=20
        )
    )
    print(json.dumps(values, indent=2))
    pinned = R / "board/a690-msm.json"
    if pinned.exists() and json.loads(pinned.read_text()) != values:
        raise SystemExit("Unexpected GPU layout, check against the active kernel")
    if not pinned.exists():
        pinned.write_text(json.dumps(values, indent=2) + "\n")


# Read only kernel-exported status. Avoid debugfs register dumps and wake requests.
SNAP = r"""
from pathlib import Path
import json, time
debug=Path('/sys/kernel/debug')
gpu=Path('/sys/bus/platform/devices/3d00000.gpu')
def status():
    return (gpu/'power/runtime_status').read_text().strip()
def capture():
    state=status()
    paths=[int(line.split()[-1]) for line in
           (debug/'interconnect/interconnect_summary').read_text().splitlines()
           if line.split()[:1]==['3d00000.gpu']]
    clocks={}
    for line in (debug/'clk/clk_summary').read_text().splitlines():
        cols=line.split()
        if len(cols)>=10 and cols[0].startswith(('gpu_cc_', 'gcc_gpu_', 'gcc_ddrss_gpu_')):
            clocks[cols[0]]=[int(cols[1]), int(cols[4])]
    return dict(before=state, after=status(), peak_kBps=paths, clocks_count_hz=clocks)
print(json.dumps(capture()),flush=True)
end=time.monotonic()+15
observed={}
while time.monotonic()<end:
    if status()=='active':
        s=capture()
        if s['after']=='active' and s['before']=='active' and any(s['peak_kBps']):
            observed[tuple(s['peak_kBps'])]=s
            if len(observed)==1: end=min(end,time.monotonic()+1)
    time.sleep(0.025)
print(json.dumps(list(observed.values())))
"""


def live(ip):
    from d30 import digest
    from probe import BIN, test

    cmd = GUARD + shlex.join(
        ["sudo", "-S", "-p", "", "--", "/usr/bin/python3", "-I", "-c", SNAP]
    )
    with sp.Popen(ssh(ip) + [cmd], stdout=sp.PIPE, stdin=sp.PIPE, text=True) as p:
        p.stdin.write(getpass.getpass("Ubuntu sudo: ") + "\n")
        p.stdin.close()
        before = json.loads(p.stdout.readline())
        # The renderer has a separate SSH session, always unprivileged.
        test(ip, panel=True)
        samples = json.loads(p.stdout.readline())
        if p.wait(timeout=5) or not samples:
            raise SystemExit("No confirmed active bandwidth and clock sample")
    out = R / ".local/gpu-live.json"
    out.parent.mkdir(exist_ok=True)
    out.write_text(
        json.dumps(
            {"probe": digest(BIN), "before": before, "active": samples}, indent=2
        )
        + "\n"
    )
    for row in samples:
        print("active peak kB/s", row["peak_kBps"], "clocks (enabled count, Hz)")
        print({k: v for k, v in row["clocks_count_hz"].items() if v[0]})


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("ip")
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument(
        "--layout", action="store_true", help="query MSM buffer layout with GET_PARAM"
    )
    mode.add_argument(
        "--load",
        action="store_true",
        help="run the offscreen panel probe while sampling clocks",
    )
    a = ap.parse_args()
    os.umask(0o077)
    if a.layout:
        return query(a.ip)
    if a.load:
        return live(a.ip)
    snapshot = json.loads(
        sp.check_output(
            ssh(a.ip) + [GUARD + "python3 -I -"], input=TREE.encode(), timeout=30
        )
    )
    db = GUARD + shlex.join(
        ["sudo", "-S", "-p", "", "--", "/usr/bin/python3", "-I", "-c", SELECT]
    )
    snapshot["cmd_db"] = json.loads(
        sp.check_output(
            ssh(a.ip) + [db],
            input=(getpass.getpass("Ubuntu sudo: ") + "\n").encode(),
            timeout=30,
        )
    )
    out = R / "board/a690-live.json"
    if out.exists() and json.loads(out.read_text()) != snapshot:
        raise SystemExit("board data changed: check GMxC and power configuration")
    out.write_text(json.dumps(snapshot, indent=2, sort_keys=True) + "\n")
    print("Read only", out)


if __name__ == "__main__":
    main()
