#!/usr/bin/env python3
"""Compare gaokun_vt_check's visible-plane SHA-256 and timestamps with FFmpeg."""
from fractions import Fraction
import argparse
import json
from pathlib import Path
import re
import subprocess as sp


def supported(mask: int, codec: str, ten=False) -> bool:
    required = {"h264": 1, "hevc": 7, "vp9": 31 if ten else 15}[codec]
    return mask in (1, 7, 15, 31) and mask & required == required


def check_board(report: str, codec: str, count: int, required: bool, ten=False):
    lines = [row for row in report.splitlines() if row.startswith("gaokun=")]
    if not required and not lines:
        return
    if len(lines)!=1:
        raise ValueError("missing unique Gaokun3 session evidence")
    row = re.fullmatch(r"gaokun=1 mask=([0-9a-f]+) in=(\d+) out=(\d+) pic=(\d+) sessions=(\d+) maps=0 bytes=0",
                       lines[0])
    if not row:
        raise ValueError("incomplete or unreleased Gaokun3 decoder")
    mask = int(row[1],16)
    dst_in, dst_out, pictures, sessions = map(int,row.groups()[1:])
    if (not supported(mask,codec,ten) or not sessions or
            (dst_in,dst_out,pictures)!=(count,count,count)):
        raise ValueError("board counters or qualified codec mismatch")


def compare(path: Path, report: str, *, require_board=False, playback=False):
    info = json.loads(sp.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=codec_name,pix_fmt,width,height:frame=width,height", "-of", "json", path]))
    stream, = info["streams"]
    codec = stream["codec_name"]
    if codec not in ("h264", "hevc", "vp9"):
        raise ValueError("expected H.264, HEVC or VP9")
    pix = {"yuv420p":"nv12","yuv420p10le":"p010le"}[stream["pix_fmt"]]
    if playback:
        proof = re.findall(r"^playback=1 mask=([0-9a-f]+) frames=(\d+) surfaces=(\d+) cancelled=\d+ maps=0 bytes=0$",
                           report, re.M)
        if len(proof)!=1:
            raise ValueError("missing AVPlayer and Metal readback evidence")
        mask=int(proof[0][0],16)
        count,surfaces=map(int,proof[0][1:])
        if (not supported(mask,codec,pix=="p010le") or
                not 0 < count <= 2048 or not 0 < surfaces < count):
            raise ValueError("unqualified playback or no IOSurface reuse")
    else:
        summary = re.findall(r"^hardware=(\d+) submitted=(\d+) input_frames=(\d+) decoded=(\d+) "
                             r"callback_errors=(\d+) status=(-?\d+)$", report, re.M)
        if len(summary) != 1:
            raise ValueError("missing unique VideoToolbox result")
        hw, submitted, count, decoded, errors, rc = map(int, summary[0])
        if hw != 1 or rc or errors or not 0 < count <= 2048 or submitted != count or decoded != count:
            raise ValueError(f"no complete hardware decode: {summary[0]}")
        check_board(report,codec,count,require_board,pix=="p010le")
    rows = re.findall(r"^frame=(\d+) time=(-?\d+)/(\d+) hash=([0-9a-f]{64})$", report, re.M)
    if sorted(int(i) for i, *_ in rows) != list(range(count)):
        raise ValueError("missing or duplicate frame")
    observed = [(Fraction(int(v),int(t)),sha) for _,v,t,sha in rows]
    if playback and observed!=sorted(observed):
        raise ValueError("playback frames out of presentation order")
    observed.sort()
    if len(set(pts for pts, _ in observed)) != count:
        raise ValueError("duplicate presentation timestamps")
    sw = sp.check_output(["ffmpeg", "-v","error","-nostdin","-hwaccel","none","-copyts",
                          "-i",path,"-map","0:v:0","-pix_fmt",pix,"-fps_mode","passthrough",
                          "-enc_time_base","demux","-f","framehash","-hash","sha256","-"],text=True)
    timebase=Fraction(re.search(r"^#tb 0: (\d+/\d+)",sw,re.M)[1])
    expected = []
    for line in sw.splitlines():
        if line and not line.startswith("#"):
            _,_,pts,_,_,sha = map(str.strip,line.split(","))
            expected.append((int(pts)*timebase,sha))
    if len(expected) != count or len(info["frames"]) != count:
        raise ValueError("decoder and reference frame counts differ")
    for n,(a,b) in enumerate(zip(observed,expected)):
        if a != b:
            raise ValueError(f"{codec} frame {n} differs: pts={a[0]}/{b[0]} digest={a[1][:12]}/{b[1][:12]}")
    evidence = "AVPlayer + Metal" if playback else "hardware=1"
    print(f"PASS {codec} {pix}: {evidence}, {count} PTS and visible-plane SHA-256 matches")


if __name__ == "__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("clip",type=Path)
    cli.add_argument("log",type=Path)
    mode=cli.add_mutually_exclusive_group()
    mode.add_argument("--playback",action="store_true",help="verify AVPlayer and Metal instead of isolated VT callbacks")
    mode.add_argument("--gaokun",action="store_true",help="also require counters from the tablet driver")
    args=cli.parse_args()
    compare(args.clip,args.log.read_text(),require_board=args.gaokun,playback=args.playback)
