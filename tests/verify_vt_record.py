#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the moving pattern and Iris deltas in gaokun_vt_record's output."""
import argparse
import json
import re
import subprocess as sp
from pathlib import Path


def verify(stem: Path, mode: str):
    log = stem.with_suffix(".log").read_text()
    clip = stem.with_suffix(".mov")
    codec, field, tag = ("h264", "avc", "avc1") if mode == "avc" else ("hevc", "hevc", "hvc1")
    if f"started codec={tag}\n" not in log or "exit=0\n" not in log:
        raise ValueError("recording did not finish")
    counters = [{k: int(v) for k, v in re.findall(r"\b(\w+)=(\d+)", row)}
                for row in log.splitlines() if row.startswith("GK3AVC ")]
    if len(counters) < 3:
        raise ValueError("missing encoder counters")
    first, last = counters[0], counters[-1]
    probe = json.loads(sp.check_output([
        "ffprobe", "-v", "error", "-show_entries",
        "stream=codec_name,width,height,nb_frames,duration:frame=best_effort_timestamp_time",
        "-of", "json", clip], timeout=20))
    video, = probe["streams"]
    if (video["codec_name"], video["width"], video["height"]) != (codec, 1280, 720):
        raise ValueError("unexpected format")
    times = [float(frame["best_effort_timestamp_time"]) for frame in probe["frames"]]
    n = len(times)
    if n < 100 or int(video["nb_frames"]) != n or not 4.5 <= float(video["duration"]) < 7:
        raise ValueError("unexpected duration or frame count")
    if any(y <= x for x, y in zip(times, times[1:])):
        raise ValueError("time regression")
    if (first["errors"] != last["errors"] or last["arp"] or not last["up"]
            or any(last[key] - first[key] != n for key in (field, "pic", "submitted", "in"))):
        raise ValueError("driver, output and codec counts do not agree")
    # Sample the middle scanline of every picture in the independent CPU decode.
    data = sp.check_output(["ffmpeg", "-v", "error", "-xerror", "-hwaccel", "none",
                            "-i", clip, "-vf", "crop=1280:2:0:360", "-pix_fmt", "gray",
                            "-fps_mode", "passthrough", "-enc_time_base", "demux", "-f", "rawvideo", "-"], timeout=30)
    if len(data) != 2560 * n:
        raise ValueError("short decode")
    phases = []
    for j in range(n):
        bars = [data[2560*j + 80 + k*160] for k in range(8)]
        phase = bars.index(min(bars))
        ordered = bars[phase:] + bars[:phase]
        if max(bars) - min(bars) < 140 or min(y-x for x, y in zip(ordered, ordered[1:])) < 9:
            raise ValueError(f"blank or invalid stripe pattern at frame {j}")
        phases.append(phase)
    changes = sum(x != y for x, y in zip(phases, phases[1:]))
    if len(set(phases)) != 8 or changes < 12:
        raise ValueError("frozen or incomplete animation")
    print(f"PASS ScreenCaptureKit {codec} frames={n} hardware={last[field]-first[field]} "
          f"duration={video['duration']} stripe_changes={changes} PTS ordered")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("hevc", "avc"))
    parser.add_argument("stem", type=Path, help="common path before .mov / .log")
    options = parser.parse_args()
    verify(options.stem, options.mode)
