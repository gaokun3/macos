#!/usr/bin/env python3
"""Decode only the isolated 512x256 Iris grey-bars diagnostic using FFmpeg."""
import argparse
import json
from pathlib import Path
import subprocess


def verify(raw: bytes, index: int = 0) -> None:
    w, h = 512, 256
    count = w * h
    if len(raw) != count * 3 // 2:
        raise ValueError(f"expected one YUV420 frame, got {len(raw)} bytes")
    y = raw[:count]
    means = [sum(y[r*w+i*64+c] for r in range(h) for c in range(64)) / (h*64)
             for i in range(8)]
    ys = sum((v-24-28*(((i % w)//64+index)%8))**2 for i, v in enumerate(y)) / count
    cs = sum((v-128)**2 for v in raw[count:]) / (count//2)
    print("Y means", *(round(v, 3) for v in means), "Y/UV RMS", round(ys**0.5, 3), round(cs**0.5, 3))
    if max(abs(v-(24+((i+index)%8)*28)) for i, v in enumerate(means)) >= 4 or max(ys, cs) >= 36:
        raise ValueError("does not match the generated luma bars and neutral chroma")


def check(path: Path, frames: int = 4, expect_ippp: bool = False) -> None:
    if not 0 < path.stat().st_size <= 16384:
        raise ValueError("unexpected diagnostic payload size")
    data = path.read_bytes()
    stream, = json.loads(subprocess.run([
        "ffprobe", "-v", "error", "-f", "h264", "-i", "pipe:0", "-show_entries",
        "stream=codec_name,width,height,pix_fmt", "-of", "json",
    ], input=data, check=True, capture_output=True, timeout=10).stdout)["streams"]
    print(stream)
    if (stream["codec_name"], stream["width"], stream["height"], stream["pix_fmt"]) != (
            "h264", 512, 256, "yuv420p"):
        raise ValueError("expected 512x256 H.264 4:2:0")
    kinds = subprocess.run([
        "ffprobe", "-v", "error", "-f", "h264", "-i", "pipe:0", "-select_streams", "v:0",
        "-show_entries", "frame=pict_type", "-of", "csv=p=0",
    ], input=data, check=True, stdout=subprocess.PIPE, timeout=10).stdout.decode("ascii").splitlines()
    print("Picture types", "".join(kinds))
    if len(kinds) != frames or (expect_ippp and kinds != list("IPPP")):
        raise ValueError("unexpected coded picture types or count")
    decoded = subprocess.run([
        "ffmpeg", "-v", "error", "-xerror", "-hwaccel", "none", "-c:v", "h264",
        "-f", "h264", "-i", "pipe:0", "-frames:v", str(frames+1), "-f", "rawvideo",
        "-pix_fmt", "yuv420p", "pipe:1",
    ], input=data, check=True, stdout=subprocess.PIPE, timeout=10)
    stride = 512 * 256 * 3 // 2
    if len(decoded.stdout) != stride * frames:
        raise ValueError("incorrect decoded frame count")
    for i in range(frames):
        verify(decoded.stdout[i*stride:(i+1)*stride], i)
    print(f"PASS {frames} H.264 pictures, 512x256 ordered grey bars via independent software decoder")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sample", type=Path)
    parser.add_argument("--frames", choices=(1, 4), type=int, default=4)
    parser.add_argument("--expect-ippp", action="store_true")
    args = parser.parse_args()
    check(args.sample, args.frames, args.expect_ippp)
