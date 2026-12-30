#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check a hardware-required VideoToolbox run against its moving luma bars."""
import argparse
import json
from pathlib import Path
import re
import subprocess


def run(file, log, force=None, pair_stats=None):
    data=log.read_text()
    def fields(line):
        return {k:int(v) for k,v in re.findall(r"\b(\w+)=(-?\d+)",line)}
    def require(ok, reason):
        if not ok:
            raise ValueError(reason)
    cfg=re.search(r"\bcodec=(hevc|h264) range=(tv|pc)",data)
    codec=cfg[1] if cfg else "h264"
    rc,w,h,n=map(int,re.search(r"create=(-?\d+) (\d+)x(\d+) n=(\d+)",data).groups())
    require(rc==0 and n>0 and n<=900 and 128<=w<=4096 and 128<=h<=4096, "unverified create")
    end=fields(next(v for v in data.splitlines() if v.startswith('finish=')))
    low="\nlow=1 " in data
    if low:
        require(end["hardware"]==1 or
                (end["hardware"]==-1 and data.splitlines().count("hw_query=-12900 present=0")==2),
                "RTVC must not return an explicit false hardware flag")
        require(not pair_stats and cfg and "rt_proof=1" in data and
                f"low=1 id=com.apple.videotoolbox.videoencoder.{codec}.rtvc\n" in data,
                "expected the Apple RTVC wrapper and an isolated hardware counter run")
    require((low or end["hardware"]==1) and end["finish"]==0 and end["errors"]==0 and
            n==end["received"]==end["sent"] and end["bytes"]==file.stat().st_size,
            "VT hardware property, callbacks, timestamps or byte count")
    board=pair_stats.read_text() if pair_stats else data
    snapshots=[fields(v) for v in board.splitlines() if v.startswith("GK3AVC ")]
    require(len(snapshots)>=2,"need before and after board counters")
    first,last=snapshots[0],snapshots[-1]
    if low:
        report=[tuple(map(int,m)) for m in re.findall(r"^GK3AVC .*? dpb=(\d+)/(\d+)/(\d+)/(\d+)",data,re.M)]
        require(len(report)==len(snapshots) and report[-1][3]-report[0][3]==n,
                "missing driver reference-buffer reports")
    total=n
    if pair_stats:
        require(cfg and force is None and not first["arp"] and "exits=0,0" in board,
                "pair requires two completed clients without forced IDR")
        both=[v for v in snapshots if v["arp"]==2]
        require(len(both)>=2 and all(both[-1][k]>both[0][k] for k in ("avc","hevc")),
                "no overlapping AVC and HEVC output")
        total=n*2
    if cfg:
        own,other=("hevc","avc") if codec=="hevc" else ("avc","hevc")
        require(last[own]-first[own]==n and last[other]-first[other]==total-n,"unexpected codec counters")
    for key in ("submitted","in","pic"):
        require(last[key]-first[key]==total,f"unexpected {key} count")
    require(last["bytes"]>first["bytes"] and first["errors"]==last["errors"] and
            not last["arp"] and last["up"],"CB15 release or encoder error")
    def sessions(line):
        return list(map(int,re.search(r"sessions=(\d+)/(\d+)",line).groups()))
    counts=[sessions(v) for v in board.splitlines() if v.startswith("GK3AVC ")]
    require(counts[-1][0]==counts[-1][1] and counts[-1][0]>counts[0][0], "session owner")
    info=json.loads(subprocess.check_output(["ffprobe","-v","error","-f",codec,"-i",str(file),
        "-show_entries","stream=codec_name,width,height,pix_fmt,color_range:frame=pict_type,key_frame","-of","json"],timeout=30))
    s,=info["streams"]
    require((s["codec_name"],s["width"],s["height"])==(codec,w,h),"unexpected coded dimensions")
    types="".join(v["pict_type"] for v in info["frames"])
    require(len(types)==n and types.startswith("I") and set(types)<=set("IP"),"frame order or type")
    require(n<4 or "P" in types,"expected inter prediction")
    keys=[j for j,f in enumerate(info["frames"]) if f["key_frame"]]
    require(keys and keys[0]==0 and len(keys)==end["idr"],"IDR count or first picture")
    require(bool(end["forced"])==(force is not None),"unexpected or missing forced IDR, check --force")
    if force is not None:
        require(0<=force<n and force in keys and types[force]=="I", "forced frame not independently decodable")
        counters=[tuple(map(int,m)) for m in re.findall(r"^GK3AVC .*? keys=(\d+)/(\d+)/(\d+)",data,re.M)]
        require(len(counters)==len(counts) and counters[-1][0]>counters[0][0] and
                all((counters[-1][j]-counters[0][j]>=1 if low else counters[-1][j]-counters[0][j]==1) for j in (1,2)),
                "expected force request and HFI command")
    expected_range={34323076:"tv",34323066:"pc"}.get(last["fmt"])  # 420v/420f printed as hex
    if pair_stats:
        # fmt is the most recent lookup on either stream. Use each
        # caller's requested range when checking its own bitstream.
        expected_range=cfg[2]
    elif cfg:
        require(cfg[2]==expected_range,"range disagrees with VT input")
    require(expected_range and s.get("color_range")==expected_range,"range disagrees with submitted IOSurface")
    pix=s["pix_fmt"]
    require(pix in ("yuv420p","yuvj420p"), "unsupported output depth")
    yerr=cerr=0
    with subprocess.Popen(["ffmpeg","-v","error","-xerror","-hwaccel","none","-c:v",codec,
           "-f",codec,"-i",str(file),"-pix_fmt",pix,"-f","rawvideo","-"],
           stdout=subprocess.PIPE) as dec:
        try:
            for j in range(n):
                buf=dec.stdout.read(w*h*3//2)
                require(len(buf)==w*h*3//2,"short frame")
                # Sample eight central regions per row, avoiding chroma / transform edges.
                for k in range(8):
                    x=(2*k+1)*w//16
                    v=24+28*((j+k)%8)
                    for row in (h//8,h//3,h//2,2*h//3,7*h//8):
                        pos=row*w+x
                        yerr=max(yerr,abs(sum(buf[pos-4:pos+4])/8-v))
                cerr=max(cerr,max(abs(b-128) for b in buf[w*h::997]))
            require(not dec.stdout.read(1) and dec.wait(timeout=10)==0, "extra frame or decoder error")
        finally:
            if dec.poll() is None:
                dec.kill()
    require(yerr<10 and cerr<12,f"rotation, stale frames, or luma/chroma mismatch {yerr}/{cerr}")
    proof="RTVC + Gen1 DPB counts" if low else "VT hardware=1"
    print(f"PASS {codec} {proof} {w}x{h} frames={n} I={types.count('I')} P={types.count('P')} "
          f"Ymax={yerr:g} UVmax={cerr} size={end['bytes']} range={expected_range} force={force} arp=0")


if __name__=="__main__":
    p=argparse.ArgumentParser()
    p.add_argument("stream",type=Path)
    p.add_argument("log",type=Path)
    p.add_argument("--force",type=int,help="zero-based frame requested as an IDR")
    p.add_argument("--pair-stats",type=Path,help="combined board log for equal-length concurrent AVC and HEVC")
    args=p.parse_args()
    run(args.stream,args.log,args.force,args.pair_stats)
