"""Recover Gaokun3 GK3LOG01 records with CRC, boot and console-offset checks."""

import argparse
import bisect
import collections
import itertools
import json
import os
import re
import struct
import subprocess
import uuid
import zlib
from pathlib import Path

from d30 import PROFILE, R, digest, require
from native_releases import HEADERS, HUD_STARTS, STARTS, VARIANTS

BLOCK = 4096
SLOTS = 1023
HEADER = struct.Struct("<8sQQQQII")
MARK = (
    b"GK3LOG01"
    + struct.pack("<II", BLOCK, SLOTS + 1)
    + uuid.UUID(PROFILE["efi"]["partuuid"]).bytes_le
)


def records(data):
    require(
        len(data) == BLOCK * (SLOTS + 1) and data.startswith(MARK),
        "wrong journal or partition",
    )
    boots = collections.defaultdict(list)
    corrupt = []
    for slot in range(1, SLOTS + 1):
        b = data[slot * BLOCK : (slot + 1) * BLOCK]
        if not any(b):
            continue
        magic, seq, boot, ms, offset, kind, n = HEADER.unpack_from(b)
        if (
            magic != b"GK3REC01"
            or not 0 < boot <= seq
            or (seq - 1) % SLOTS + 1 != slot
            or not 1 <= kind <= 5
            or n > 4044
            or (kind == 1 and boot != seq)
            or zlib.crc32(b[:-4]) != int.from_bytes(b[-4:], "little")
        ):
            corrupt.append(slot)
            continue
        boots[boot].append((seq, ms, offset, kind, b[HEADER.size : HEADER.size + n]))
    return {k: sorted(v) for k, v in boots.items()}, corrupt


def mp_registers(text):
    """Same counters in an early USB checkpoint or a periodic session record."""
    fields = {}
    for line in text.splitlines():
        group, _, body = line.removeprefix("GK3USB ").partition(" ")
        if group not in (
            "MPREG",
            "MPFAULT",
            "MPDMA",
            "MPIO",
            "MPBOOT",
            "MPBUF",
            "MPCBLIVE",
            "MPS2LIVE",
        ):
            continue
        for key, raw in re.findall(r"\b(\w+)=([0-9a-f]{1,16})(?= |$)", body):
            if key in {
                "cmd",
                "sts",
                "crcr",
                "iman",
                "port",
                "clocks",
                "gfsr",
                "fsr",
                "gsts",
                "synr1",
                "rings",
                "high",
                "orig",
                "opts",
                "seen",
                "wcMask",
                "other",
                "hi",
                "unk",
            }:
                fields[f"{group}.{key}"] = int(raw, 16)
            elif raw.isdecimal():
                fields[f"{group}.{key}"] = int(raw)
    return fields


def controller_bits(values, prefix):
    decoded = {}
    for field, mask, label in (
        ("cmd", 1, "run"),
        ("sts", 1, "halted"),
        ("sts", 4, "hse"),
        ("crcr", 8, "crr"),
        ("iman", 1, "ip"),
        ("iman", 2, "ie"),
        ("port", 1, "ccs"),
    ):
        value = values.get(prefix + "." + field)
        if value is not None and value != 0xFFFFFFFF:
            decoded[label] = bool(value & mask)
    return decoded


def cover_runtime(hud, samples):
    timeline = []
    by_ms = {row["ms"]: row for row in samples}
    for ms, text in hud:
        values = mp_registers(text)
        if not values:
            continue
        point = {"ms": ms, **values}
        if not text.startswith("GK3USB "):
            point.update(
                {
                    k: v
                    for k, v in by_ms.get(ms, {}).items()
                    if k.startswith(
                        ("EPSS.", "FRAME.", "COVER.", "HID.", "PHASE.", "MEM.")
                    )
                }
            )
        point.update(controller_bits(values, "MPREG"))
        timeline.append(point)
    return timeline


def wifi_probe_evidence(hud):
    """Decode the last W1 snapshot without ever joining two journal records."""
    layout = ("pwr clk pins rc ep", "cfg off entry link atu id",
              "bar pa bytes ver stat", "bhi ee status soc tempAtu")
    for ms, body in reversed(hud):
        rows = [line[6:] for line in body.splitlines() if line.startswith("WIFI1 ")]
        if not rows:
            continue
        match = re.match(r"end=([a-z0-9-]+)(?: |$)", rows[0])
        report = {"ms": ms, "end": match[1] if match else None, "complete": False,
                  "ready": False}
        if not match or len(rows) != len(layout):
            return report
        rows[0] = rows[0][match.end():]
        values = {}
        for row, fields in zip(rows, layout):
            tokens = row.split()
            if len(tokens) != len(fields.split()):
                return report
            for key, token in zip(fields.split(), tokens):
                item = re.fullmatch(key + r"=([a-fA-F0-9]{1,8})", token)
                if not item:
                    return report
                values[key] = int(item[1], 16)
        report.update(complete=True, registers=values)
        # Separate pinned-RAM layout evidence from the actual PCIe read.
        ram = re.search(r"^W1RAM pages=(\d+) layout=([01]) leaves=([01]) vacant=([01])$",
                        body, re.MULTILINE)
        if ram:
            pages, layout_ok, leaves, vacant = map(int, ram.groups())
            report["nvme_inventory"] = {
                "pages": pages, "layout": bool(layout_ok), "leaves": bool(leaves),
                "vacant": bool(vacant),
                "consistent": 0 < pages <= 16 and layout_ok == leaves == vacant == 1,
            }
        # These observations establish read access only, not an active SID,
        # the size of the full PCI BAR, DMA isolation or network service.
        v = values
        report["ready"] = (
            report["end"] == "ready" and v["tempAtu"] == 0
            and 0x80000000 <= v["pwr"] < 0xFFFFFFFF and v["clk"] == 0
            and v["id"] == 0x110317CB and v["rc"] & 6 == v["ep"] & 6 == 2
            and v["link"] & 0x3F0 != 0 and not v["link"] & 0x800 and v["atu"] != 0
            and v["bar"] >= 0x1000 and v["bar"] & 0xFF3 == 0
            and v["pa"] % 4096 == 0 and 4096 <= v["bytes"] <= 0x20000
            and 0x30300000 <= v["pa"] <= 0x32000000 - v["bytes"]
            and v["bhi"] % 4 == 0 and 0 < v["bhi"] <= v["bytes"] - 0x40
            and 0 < v["ver"] < 0xFFFFFFFF
            and all(v[k] != 0xFFFFFFFF for k in ("cfg", "off", "stat", "ee", "status", "soc"))
        )
        return report
    return None


def se6_evidence(hud):
    for ms, body in reversed(hud):
        if not re.search(r"^SPI6 ", body, re.MULTILINE):
            continue
        match = re.search(
            r"^SPI6 end=([a-z0-9-]+) halt=([0-9a-f]+) hw=([0-9a-f]+) fw=([0-9a-f]+) proto=(\d+)\n"
            r"SPI6 if=([0-9a-f]+) state=([0-9a-f]+) dma=([0-9a-f]+) depth=(\d+) bits=(\d+)$",
            body, re.MULTILINE,
        )
        if not match:
            return {"ms": ms, "end": "incomplete", "fifo_candidate": False}
        fields = ("halt", "hw", "fw", "proto", "if", "state", "dma", "depth", "bits")
        v = {k: int(x, 10 if k in ("proto", "depth", "bits") else 16)
             for k, x in zip(fields, match.groups()[1:])}
        major, minor = v["hw"] >> 28, (v["hw"] >> 16) & 0xfff
        return {
            "ms": ms, "end": match[1], **v,
            "fifo_candidate": match[1] == "ready" and v["halt"] == 0
            and 0 < v["hw"] < 0xffffffff and (v["fw"] >> 8) & 255 == v["proto"] == 1
            and not (v["if"] | v["state"] | v["dma"]) & 1
            and 4 <= v["depth"] <= (255 if (major, minor) >= (3, 10) else 63)
            and v["bits"] == 32,
        }
    return None


def preflight_evidence(samples):
    fields = ("take", "adopted", "back", "miss", "closed", "KiB", "us", "wait", "defer")
    for row in reversed(samples):
        if not any(k.startswith("PF.") for k in row):
            continue
        if not all("PF."+f in row for f in fields):
            return {"ms": row["ms"], "complete": False}
        values = {f: row["PF."+f] for f in fields}
        # Separate atomics may race a completion. A nonzero balance means
        # an unsettled snapshot and cannot by itself establish a leak.
        return {"ms": row["ms"], "complete": True, **values,
                "balance": values["take"] - values["adopted"] - values["back"],
                "pool_clear_observed": values["adopted"] > 0 and values["KiB"] > 0}
    return None


def login_keyboard_evidence(console, hud):
    """Separate installation from process sightings. No keystroke or UI inference."""
    # Launches shorter than a regular sample can still have a dyld reason.
    # AMFI sometimes prefixes the exit on the same line. Only count this
    # executable, never xpcproxy using the same PID or unrelated services.
    launches = re.findall(rb"\bexec: pid \d+ gaokun-osk(?=\s|$)", console)
    exits = re.findall(
        rb"\bexit: pid \d+ gaokun-osk status (0x[0-9a-fA-F]+|\d+)([^\r\n]*)", console
    )
    checkpoints = {
        tuple(map(int, hit))
        for hit in re.findall(
            rb"\bGK3OSK mode=([12]) rc=(-?\d+) changed=([0-3])(?=\s|$)", console
        )
    }
    sightings = []
    desktop_both = []
    changes = []
    for ms, body in hud:
        row = re.search(
            r"(?m)^OSK mode=([12]) rc=(-?\d+) changed=([0-3]) agent=(\d+) assist=(\d+)"
            r"(?: turns=(\d+))?$",
            body,
        )
        if not row:
            continue
        mode, rc, changed, agent, assist = map(int, row.groups()[:5])
        if row[6] is not None:
            changes.append(int(row[6]))
        checkpoints.add((mode, rc, changed))
        # loginwindow may continue running after login. Only classify the
        # pre-desktop interval when WS and loginwindow are in this record.
        session = re.search(
            r"(?m)^WS (\d+) login (\d+) Finder (\d+) Dock (\d+)\b", body
        )
        before_desktop = False
        if session:
            ws, login, finder, dock = map(int, session.groups())
            before_desktop = bool(ws and login and not (finder or dock))
            if ws and finder and dock and agent and assist:
                desktop_both.append(ms)
        sightings.append((ms, agent, assist, before_desktop))
    if not checkpoints:
        return None
    if len(checkpoints) != 1:
        return {"conflicting_file_results": True, "samples": len(sightings)}
    mode, rc, changed = next(iter(checkpoints))
    return {
        "mode": "install" if mode == 1 else "remove",
        "file_rc": rc,
        "console_exec_count": len(launches),
        "console_exit_count": len(exits),
        "console_missing_lc_uuid": any(
            b"missing LC_UUID load command" in line for _, line in exits
        ),
        "changed": [key for bit, key in ((1, "agent"), (2, "plist")) if changed & bit],
        "samples": len(sightings),
        "agent_first_ms": next((ms for ms, a, _, _ in sightings if a), None),
        "assist_first_ms": next((ms for ms, _, b, _ in sightings if b), None),
        "both_before_desktop_ms": next(
            (ms for ms, a, b, pre in sightings if a and b and pre), None
        ),
        "both_samples": sum(bool(a and b) for _, a, b, _ in sightings),
        "both_with_desktop_first_ms": desktop_both[0] if desktop_both else None,
        "both_with_desktop_last_ms": desktop_both[-1] if desktop_both else None,
        "both_with_desktop_samples": len(desktop_both),
        "desktop_helper_changes": max(changes, default=None),
    }


def gpu_counter_interval(prev, cur):
    """A690 CP0 and CX busy deltas over a common, validated 19.2 MHz interval."""
    if prev.get("A1.rc") != 0 or cur.get("A1.rc") != 0:
        return {"error": "missing_or_invalid_sample"}
    deltas = {}
    for field in ("xo", "cp", "busy", "cpuUs"):
        key = "A1." + field
        start, end = prev.get(key), cur.get(key)
        if not all(isinstance(x, int) and 0 <= x < (1 << 64) for x in (start, end)):
            return {"error": "missing_counter"}
        if end < start:
            return {"error": "counter_reset"}
        deltas[field] = end - start
    us, xo, cycles, busy = (deltas[k] for k in ("cpuUs", "xo", "cp", "busy"))
    # Avoid spanning suspend, a long journal gap or a stalled reference clock.
    # One ms skew per snapshot is already bounded by the worker.
    if not 100_000 <= us <= 10_000_000 or abs(xo * 10 - us * 192) > us * 192 // 50:
        return {"error": "timebase"}
    # Allow 1% skew above the board's 690 MHz ceiling. Do not force bad
    # observations to the requested OPP or report activity above 100%.
    if busy > xo or cycles * 19_200 > xo * 696_900 or (busy and not cycles):
        return {"error": "counter_range"}
    return {
        "xo_ticks": xo,
        "cp_cycles": cycles,
        "busy_ticks": busy,
        # Idle clock gating and a stopped counter look identical here.
        "effective_khz": round(cycles * 19_200 / xo) if cycles else None,
        "busy_pct": round(busy * 100 / xo, 2),
    }


def gpu_telemetry(perf, desktop_ms):
    readings = [s for s in perf["samples"] if "A1.rc" in s]
    if not readings:
        return None
    valid_temps = [
        s["A1.temp_dC"] for s in readings
        if s.get("A1.mask") == 255 and isinstance(s.get("A1.temp_dC"), int)
        and -2040 <= s["A1.temp_dC"] <= 2040
    ]
    windows = [r for r in perf["intervals"] if "a1" in r]
    valid = [r for r in windows if "error" not in r["a1"]]
    active = [r for r in valid if desktop_ms is not None and
              r["start_ms"] >= desktop_ms and r["reports"]]

    def weighted(rows):
        ticks = sum(r["a1"]["xo_ticks"] for r in rows)
        if not ticks:
            return None
        cycles = sum(r["a1"]["cp_cycles"] for r in rows)
        return {
            "intervals": len(rows),
            "effective_khz": round(cycles * 19_200 / ticks) if cycles else None,
            "busy_pct": round(sum(r["a1"]["busy_ticks"] for r in rows) * 100 / ticks, 2),
        }

    return {
        "samples": len(readings),
        "boot_request_khz": readings[0].get("A1.bootKHz"),
        "sample_status": dict(collections.Counter(s["A1.rc"] for s in readings)),
        "all_sensors_valid_samples": len(valid_temps),
        "peak_gpuss_c": max(valid_temps) / 10 if valid_temps else None,
        "invalid_intervals": dict(collections.Counter(
            r["a1"]["error"] for r in windows if "error" in r["a1"]
        )),
        "all": weighted(valid),
        "touch_active": weighted(active),
    }


def dcvs_evidence(samples, hud):
    """Runtime ACKs and a possible normal power transition. Never infer clocks."""
    seen = [s for s in samples if "DCVS.state" in s]
    stops = []
    for ms, text in hud:
        match = re.fullmatch(
            r"GK3Power: (notify-restart|notify-halt)\n"
            r"DCVS retire=(\d+) ack=(\d+) err=(\d+) votes=(\d+)", text.strip()
        )
        if match:
            state, level, error, changes = map(int, match.groups()[1:])
            stops.append({"ms": ms, "phase": match[1], "state": state, "ack": level,
                          "error": error, "changes": changes,
                          "floor_confirmed": state == 2 and level == 1 and error == 0})
    if not seen and not stops:
        return None
    last = seen[-1] if seen else {}
    return {
        "samples": len(seen),
        "last": {k[5:]: v for k, v in last.items() if k.startswith("DCVS.")},
        "first_worker_ms": next((s["ms"] for s in seen if s["DCVS.state"] == 1), None),
        "first_boost_observed_ms": next(
            (s["ms"] for s in seen if s.get("DCVS.high", 0) > 1 and s.get("DCVS.votes", 0)), None
        ),
        "error_samples_ms": [s["ms"] for s in seen if s.get("DCVS.err")],
        "retirement": stops,
    }


def cache_scope_evidence(perf, desktop_ms):
    """Keep full-maintenance observation and actual omissions distinct."""
    rows = [s for s in perf["samples"] if "A2B.req" in s]
    if not rows:
        return None
    last = {k[4:]: v for k, v in rows[-1].items() if k.startswith("A2B.")}
    windows = [r for r in perf["intervals"] if desktop_ms is not None and
               r["start_ms"] >= desktop_ms and r["reports"]]

    def percent(part, total):
        if part is None or not total or part > total:
            return None
        return round(part * 100 / total, 2)

    def total(key):
        if not windows or any(i.get(key) is None for i in windows):
            return None
        return sum(i[key] for i in windows)

    requested = last["req"]
    mode = last.get("mode")
    pub, acq = total("A2B.pubKiB"), total("A2B.acqKiB")
    expected = total("A2B.couldKiB")
    skipped, saved = total("A2B.skipKiB"), total("A2B.savedKiB")
    copies = total("presents")
    missing = any(k not in last for k in (
        "mode", "wire", "ok", "use", "pubKiB", "couldKiB", "skipKiB", "acqKiB", "savedKiB"
    ))
    if missing:
        state = "incomplete_record"
    elif mode != requested or mode not in (1, 2):
        state = "unavailable"
    elif mode == 1 and (last["use"] or last["skipKiB"] or last["savedKiB"]):
        state = "observation_violation"
    elif not last["wire"]:
        state = "legacy_only"
    elif not last["ok"]:
        state = "full_fallback"
    elif mode == 1:
        state = "observation_only"
    elif last["use"] and (last["skipKiB"] or last["savedKiB"]):
        state = "scoped_observed"
    else:
        state = "no_omission_observed"
    return {
        "state": state, "last": last,
        "active_intervals": len(windows),
        "active_publish_potential_pct": percent(expected, pub),
        "active_publish_omitted_pct": percent(skipped, pub),
        "active_retire_omitted_pct": percent(saved, acq),
        "active_omitted_mib_per_copy": (
            round((skipped + saved) / (1024 * copies), 3)
            if copies and skipped is not None and saved is not None else None
        ),
    }


def performance(hud):
    """Separate accepted presents from active scanout duration, without inferring panel FPS."""
    measurements = []
    for ms, text in hud:
        if not re.search(r"^GOP accepted=", text, re.MULTILINE):
            continue
        values = {"ms": ms}
        if match := re.search(r"^WS (\d+) login ", text, re.MULTILINE):
            values["session_pid"] = int(match[1])
        for row in text.splitlines():
            group = row.split(" ", 1)[0]
            if group not in {
                "GOP",
                "SCAN",
                "WALL",
                "EPSS",
                "FRAME",
                "COST",
                "TP",
                "TPERR",
                "CONTACT",
                "DIGIT",
                "GPU",
                "USB",
                "BL",
                "EC",
                "BTN",
                "COVER",
                "PAD",
                "HID",
                "OSK",
                "FENCE",
                "PAR",
                "MEM",
                "BO",
                "PHASE",
                "PROBE",
                "A1",
                "A2",
                "A2B",
                "PF",
                "DCVS",
                "PMAP",
            }:
                continue
            for field, value in re.findall(r"(\w+)=(-?[0-9a-fA-F]+(?:/\d+)?)", row):
                if group == "BO" and field == "failure":
                    data = int(value, 16)
                elif group in ("COVER", "OSK", "A1") and field == "rc":
                    data = int(value)
                elif field in {
                    "result",
                    "last",
                    "images",
                    "global",
                    "CB0",
                    "CB1",
                    "rc",
                    "mark",
                    "pipe",
                    "port",
                    "startPort",
                    "fourcc",
                }:
                    data = int(value, 16)
                elif "/" in value:
                    data = list(map(int, value.split("/")))
                else:
                    data = int(value)
                values[f"{group}.{field}"] = data
        values.update(mp_registers(text))
        measurements.append(values)
    intervals = []
    for prev, cur in itertools.pairwise(measurements):
        dt = cur["ms"] - prev["ms"]
        if dt <= 0:
            continue

        def delta(key, a=prev, b=cur):
            return (
                b[key] - a[key] if key in a and key in b and b[key] >= a[key] else None
            )

        n = delta("GOP.copies")
        if n is None:
            continue
        record = {
            "start_ms": prev["ms"],
            "duration_ms": dt,
            "presents": n,
            "accepted": delta("GOP.accepted"),
            "rejected": delta("GOP.rejected"),
            "reports": delta("TP.hid"),
            "downs": delta("TP.down"),
            "ups": delta("TP.up"),
            "requested_khz": cur.get("EPSS.req"),
            "domain_state_khz": cur.get("EPSS.state"),
        }
        flush = delta("COST.flushSumUs")
        if "A1.rc" in prev or "A1.rc" in cur:
            record["a1"] = gpu_counter_interval(prev, cur)
        if "A2B.req" in cur and cur.get("A2B.mode") == prev.get("A2B.mode"):
            for field in ("wire", "ok", "use", "old", "pubKiB", "couldKiB",
                          "skipKiB", "acqKiB", "savedKiB"):
                key = "A2B." + field
                record[key] = delta(key)
        copy = delta("COST.copySumUs")
        if n and n == delta("FRAME.n") and flush is not None and copy is not None:
            record.update(
                flush_mean_us=round(flush / n),
                copy_mean_us=round(copy / n),
                scanout_us=flush + copy,
                measured_scanout_percent=round((flush + copy) / (10 * dt), 2),
            )
        if "FENCE.sumUs" in prev and "FENCE.sumUs" in cur:
            record["fence_sum_us"] = (
                cur["FENCE.sumUs"] - prev["FENCE.sumUs"]
            ) & 0xFFFFFFFF
        if "PAR.mask" in cur:
            record["parallel_mask"] = cur["PAR.mask"]
            record["parallel_steady"] = cur["PAR.mask"] == prev.get("PAR.mask")
            for key in (
                "PHASE.n",
                "PHASE.publishUs",
                "PHASE.sweepUs",
                "MEM.MiB",
                "PROBE.lockBusy",
                "A2.hit",
                "A2.wait",
                "A2.reject",
                "A2.first",
                "A2.poll",
                "BO.refused",
            ):
                record[key] = delta(key)
        if "SCAN.blank" in cur:
            # Deltas over the sampling interval. Do not infer a shared
            # allocation or a causal relationship from coincident events.
            for key in (
                "SCAN.blank",
                "SCAN.rejected",
                "SCAN.bga",
                "SCAN.badFmt",
                "SCAN.gated",
                "SCAN.ahead",
                "SCAN.afterGate",
                "SCAN.duringCopy",
                "SCAN.reuse",
                "WALL.exits",
                "WALL.nonzero",
                "WALL.denied",
                "GPU.opens",
                "GPU.closes",
                "COVER.spurious",
                "COVER.fallback",
                "COVER.unhandled",
            ):
                record[key] = delta(key)
        intervals.append(record)
    return {"samples": measurements, "intervals": intervals}


def desktop_evidence(samples, events, summary):
    """Require the same WS and rising hardware fences alongside visible presents."""
    registered = all(
        any(e.startswith(prefix) for e in events)
        for prefix in (
            "GK3GPU CB0 dynamic rc=0 ",
            "GK3GPU NativeAdrenoGPU registered chip=6090000 gmem=4194304",
            "GK3GPU AGXAccelerator registered id=",
            "GK3GPU desktop publish=0",
        )
    )
    fields = ("GPU.global", "GPU.CB0", "GPU.CB1", "GPU.irq")
    active = [r for r in samples if r.get("GPU.opens", 0) > 0]

    # ARM_SMMU_CB_FSR_FORMAT is bits 10:9. Only FAULT bits indicate
    # exceptions. Preserve the complete sampled value in performance.json.
    def fault(row, key):
        value = row.get(key, 0)
        return value & 0xC00001FE if key in ("GPU.CB0", "GPU.CB1") else value

    faults = [r["ms"] for r in samples if any(fault(r, k) for k in fields)]
    consecutive = best = 0
    advancing = []
    previous = None
    for r in samples:
        valid = (
            r.get("GPU.WS", 0) > 0
            and r["GPU.WS"] == r.get("session_pid")
            and r.get("GPU.images", 0) == 6
            and r.get("GPU.mark", 0) == 0x6803
            and r.get("GPU.opens", 0) > 0
            and r.get("GPU.selectors", 0) > 0
            and r.get("GPU.submitted", 0) >= r.get("GPU.completed", 0) > 2
            and isinstance(r.get("GPU.submit"), list)
            and r["GPU.submit"][0] > r["GPU.submit"][1]
            and all(k in r and not fault(r, k) for k in fields)
            and r.get("GOP.rejected") == 0
        )
        if (
            previous
            and valid
            and 0 < r["ms"] - previous["ms"] <= 6000
            and previous["GPU.WS"] == r["GPU.WS"]
            and r["GPU.submit"][0] > previous["GPU.submit"][0]
            and all(
                k in r and k in previous and r[k] > previous[k]
                for k in (
                    "GPU.submitted",
                    "GPU.completed",
                    "GOP.copies",
                    "GOP.accepted",
                )
            )
        ):
            consecutive += 1
            best = max(best, consecutive)
            advancing.append(
                [r["ms"], r["GPU.submitted"], r["GPU.completed"], r["GOP.copies"]]
            )
        else:
            consecutive = 0
        previous = r if valid else None
    return {
        "registered": registered,
        "client_samples": len(active),
        "fault_ms": faults,
        "advancing_ms_submitted_completed_copies": advancing,
        "consecutive_intervals": best,
        "rendering_observed": bool(
            summary["pm4_observed"]
            and registered
            and best >= 2
            and not faults
            and summary["first_finder_ms"]
            and summary["first_dock_ms"]
            and len({r.get("session_pid") for r in active if r.get("session_pid")}) == 1
        ),
    }


def presentation_summary(summary, perf):
    last = summary["last_performance_sample"] or {}
    # These are interval counts, not a panel refresh rate or a touch benchmark.
    interactive = [
        r
        for r in perf["intervals"]
        if summary["first_finder_ms"] is not None
        and r["start_ms"] >= summary["first_finder_ms"]
        and r["reports"]
    ]
    duration = sum(i["duration_ms"] for i in interactive)
    copies = sum(i["presents"] for i in interactive)
    n = last.get("FRAME.n", 0)
    polls = last.get("GPU.wait", [0, 0])
    if not isinstance(polls, list):
        polls = [0, 0]
    requests = last.get("GPU.requests")
    # Use the same sampling rule on D37 and D38. Exclude the first
    # interval straddling worker startup, and never fabricate missing data.
    measured = [
        r
        for r in interactive
        if r.get("parallel_steady", True) and "scanout_us" in r and "fence_sum_us" in r
    ]
    total = sum(i["presents"] for i in measured)
    stage = [
        r
        for r in measured
        if all(
            r.get(k) is not None
            for k in ("PHASE.n", "PHASE.publishUs", "PHASE.sweepUs")
        )
    ]
    submits = sum(i["PHASE.n"] for i in stage)
    # Use all touch-active desktop intervals, including stalled intervals
    # with zero copies. PROBE also sees non-display probes. A2 is display-only.
    def per_copy(key):
        if not copies or any(i.get(key) is None for i in interactive):
            return None
        return round(sum(i[key] for i in interactive) / copies, 3)

    return {
        "active_lock_busy_per_copy": per_copy("PROBE.lockBusy"),
        "active_cache_mib_per_copy": per_copy("MEM.MiB"),
        "active_fence_rechecks_per_copy": {
            k: per_copy("A2." + k) for k in ("hit", "wait", "reject", "first", "poll")
        } if "A2.hit" in last else None,
        "active_profile_copies": total,
        "active_scanout_us_per_copy": round(
            sum(i["scanout_us"] for i in measured) / total, 1
        )
        if total
        else None,
        "active_fence_us_per_copy": round(
            sum(i["fence_sum_us"] for i in measured) / total, 1
        )
        if total
        else None,
        "active_publish_us_per_submit": round(
            sum(i["PHASE.publishUs"] for i in stage) / submits, 1
        )
        if submits
        else None,
        "active_sweep_us_per_submit": round(
            sum(i["PHASE.sweepUs"] for i in stage) / submits, 1
        )
        if submits
        else None,
        "unavailable_fence_samples": sum(
            bool(t.get("GPU.probeMiss")) for t in perf["samples"]
        )
        if "PAR.mask" in last
        else None,
        "active_intervals": len(interactive),
        "active_ms": duration,
        "active_copies": copies,
        "active_copies_per_second": round(1000 * copies / duration, 2)
        if duration
        else None,
        "mean_flush_us": round(last.get("COST.flushSumUs", 0) / n, 1) if n else None,
        "mean_rotate_us": round(last.get("COST.copySumUs", 0) / n, 1) if n else None,
        "half_frames": last.get("GPU.half"),
        "gate_ready": last.get("GPU.gate") == 1 if "GPU.gate" in last else None,
        "gate_checked": last.get("GPU.checked"),
        "gate_waited": last.get("GPU.pending"),
        "gate_peak_us": last.get("GPU.peakUs"),
        "display_fence_waits": last.get("FENCE.waits"),
        "display_fence_sum_us_u32": last.get("FENCE.sumUs"),
        "display_waits_at_least_8ms": last.get("FENCE.over8"),
        "gate_slow": last.get("GPU.slow"),
        "panel_armed": last.get("GPU.panelArms"),
        "panel_irqs": last.get("GPU.panelIRQ"),
        "panel_arm_races": last.get("GPU.panelRace"),
        "panel_wakes": last.get("GPU.panelWake"),
        "panel_timer_fallbacks": last.get("GPU.panelTimer"),
        "irq332_flush": last.get("GPU.flushIRQ"),
        "wait_requests": requests,
        "polls": polls[0],
        "polls_incomplete_or_error": polls[1],
        "polls_per_request": round(polls[0] / requests, 2) if requests else None,
        "wakeups": last.get("GPU.wakes"),
        "deadline_wakes": last.get("GPU.expired"),
        "race_avoided": last.get("GPU.races"),
    }


def shared_va_evidence(console, events, samples):
    """Report the shared VA claim and pool separately from available RAM."""
    claim = re.search(
        rb"kmem_data_shared_range\s*: (0x[0-9a-f]+) - (0x[0-9a-f]+)", console
    )
    size = (int(claim[2], 16) - int(claim[1], 16)) >> 20 if claim else None
    text = "\n".join(events)
    budget = re.search(
        r"WC budget sharedMiB=(\d+) nonPoolMiB=(\d+) requestMiB=(\d+)", text
    )
    pool = re.search(r"WC pool MiB=(\d+) rc=([0-9a-f]+)", text)
    last = samples[-1] if samples else {}
    return {
        "range_mib": size,
        "non_pool_target_mib": int(budget[2]) if budget else None,
        "pool_requested_mib": int(budget[3]) if budget else None,
        "pool_mib": int(pool[1]) if pool else None,
        "pool_status": int(pool[2], 16) if pool else None,
        "pool_peak_mib": last.get("GPU.poolPeak"),
        "scattered_allocations": last.get("GPU.scattered"),
        "upl_no_space": len(re.findall(rb"ubc_upl_map kr=0x0*3\b", console)),
    }


def usb_evidence(console, hud, *, batched=False):
    # A successful Apple start() is not enumeration. Never export reports.
    # D36.3 groups multiple lines into one CRC-protected record. For this
    # profile, evaluate completeness on the persistent batches themselves.
    persisted = [
        line
        for _, body in hud
        if body.startswith("GK3USB ")
        for line in body.splitlines()
        if line.startswith("GK3USB ")
    ]
    trace = list(
        dict.fromkeys(
            [
                *persisted,
                *(
                    []
                    if batched
                    else re.findall(
                        r"GK3USB [^\r\n]+", console.decode(errors="replace")
                    )
                ),
            ]
        )
    )
    controllers = {}
    for line in trace:
        m = re.match(r"^GK3USB (mp|c0|c1) (.*)$", line)
        if not m:
            continue
        dev = controllers.setdefault(m[1], {"ports": {}})
        if caps := re.search(r"\bhcs=([0-9a-f]+)/([0-9a-f]+)\b", m[2]):
            dev["hcs"] = [int(v, 16) for v in caps.groups()]
        fields = dict(re.findall(r"(\w+)=([0-9a-f]+)(?= |$)", m[2]))
        if "port" in fields:
            dev["ports"][fields["port"]] = {
                k: int(v, 16 if k == "portsc" else 10)
                for k, v in fields.items()
                if k != "port"
            }
        else:
            for k, v in fields.items():
                if k in {
                    "clocks",
                    "sid",
                    "dwc",
                    "ctl",
                    "cap",
                    "hcc",
                    "db",
                    "rt",
                    "cmd",
                    "sts",
                    "iman",
                    "erst",
                    "used",
                    "legacy",
                }:
                    dev[k] = int(v, 16)
                elif k in {
                    "irq",
                    "role",
                    "released",
                    "noop",
                    "code",
                    "detached",
                    "retained",
                }:
                    dev[k] = int(v)
    names = ("mp",) if "GK3USB scope=mp" in persisted else ("mp", "c0", "c1")
    missing = [k for k in names if "released" not in controllers.get(k, {})]
    mask = sum(
        1 << i
        for i, k in enumerate(names)
        if controllers.get(k, {}).get("released") == 1
    )
    complete = not missing
    if batched:
        complete = (
            complete
            and "GK3USB report truncated" not in persisted
            and f"GK3USB survey end released={mask}" in persisted
            and all(f"GK3USB {name} survey begin" in persisted for name in names)
        )
    return {
        "events": trace,
        "controllers": controllers,
        "entered": bool(trace),
        "scope": list(names),
        "missing_controllers": missing,
        "complete": complete,
    }


def mp_qualification(events):
    """Keep partial breadcrumbs. A passed command never implies a working HID."""
    groups = {
        "MPFW",
        "MPAUDIT",
        "MPID",
        "MPPATH",
        "MPCB",
        "MPCBA",
        "MPCBPOST",
        "MPS2LINK",
        "MPS2ATTR",
        "MPS2",
        "MPS2POST",
        "MPDOMAIN",
        "MPSTREAM",
        "MPPEER",
        "MPREF",
        "MPPOOL",
        "MPCLASS",
        "MPBAND",
        "MPRESULT",
        "MPLOOK",
        "MPSKIP",
        "MPBANK",
        "MPPT",
        "MPPLAN",
        "MPONE",
        "MPFMT",
        "MPPAGE",
        "MPPROBE",
        "MPTEST",
        "MPSTOP",
        "MPGATE",
    }
    fields = {}
    bank_checks = []
    page_checks = []
    for line in events:
        name, _, data = line.removeprefix("GK3USB ").partition(" ")
        if name not in groups:
            continue
        row = {}
        for key, raw in re.findall(r"\b(\w+)=(-?[0-9a-f]{1,16})(?= |$)", data):
            if key in {
                "used",
                "high",
                "sid",
                "mask",
                "cr0",
                "id0",
                "id1",
                "id2",
                "fsr",
                "gsts",
                "sts",
                "crcr",
                "gfsr",
            }:
                value = int(raw, 16)
            elif raw.removeprefix("-").isdecimal():
                value = int(raw)
            else:
                continue
            fields[f"{name}.{key}"] = value
            row[key] = value
        if name == "MPPAGE":
            page_checks.append(row)
        if name == "MPLOOK":
            bank_checks.append({"look": row})
        elif (
            name in ("MPBANK", "MPSKIP")
            and bank_checks
            and row.get("cb") == bank_checks[-1]["look"].get("cb")
        ):
            bank_checks[-1]["state" if name == "MPBANK" else "skipped"] = row
    if not fields:
        return None
    # This run can qualify an inactive CPU-built graph. It never leases
    # a bank, submits a command or proves a live device mapping.
    if any(k.startswith(("MPDOMAIN.", "MPPLAN.", "MPPT.")) for k in fields):
        fields["audit_only"] = True
        fields["inactive_tables_verified"] = all(
            fields.get(k) == v
            for k, v in {
                "MPAUDIT.active": 0,
                "MPGATE.host": 0,
                "MPPLAN.attached": 0,
                "MPPLAN.tables": 0,
                "MPPT.rc": 0,
                "MPPT.complete": 1,
                "MPPT.tables": 3,
                "MPPT.leaves": 4,
                "MPPT.reads": 1536,
                "MPPT.active": 0,
            }.items()
        )
        if "MPPT.distinct" in fields:
            # The IOVA used for the private graph must never be treated
            # as a working address on the inherited firmware domain.
            fields["inactive_distinct_iova_verified"] = (
                fields["inactive_tables_verified"] and fields["MPPT.distinct"] == 1
            )
        # #7393 had just one exact MP slot but three streams used the same
        # old CB. No MPBANK was recorded. Distinguish those three facts.
        exact = (
            fields.get("MPPATH.sid") == 0x800
            and fields.get("MPPATH.hits") == 1
            and fields.get("MPPATH.slot") == 8
            and fields.get("MPPATH.cb") == 6
            and fields.get("MPSTREAM.exact") == 1
            and fields.get("MPSTREAM.mask") == 0
        )
        fields["mp_selector_exact"] = exact
        refs = fields.get("MPSTREAM.cb6refs")
        if refs is not None:
            fields["source_shared"] = refs > 1
        if "MPPEER.matches" in fields:
            fields["shared_with_both_usb_c"] = (
                exact
                and refs == 3
                and fields.get("MPPEER.matches") == 1
                and fields.get("MPPEER.shared") == 1
                and fields.get("MPPEER.other") == 0
                and fields.get("MPPEER.c0") == fields.get("MPPEER.c1") == 1
            )
        if bank_checks:
            fields["bank_checks"] = bank_checks
            fields["skipped_enabled_banks"] = [
                b["look"]["cb"]
                for b in bank_checks
                if b.get("skipped", {}).get("enabled") == 1 and "cb" in b["look"]
            ]
        candidate = fields.get("MPBANK.cb")
        if "MPPEER.matches" in fields:
            last = bank_checks[-1] if bank_checks else {}
            look = last.get("look", {})
            source_ok = (
                fields.get("MPPEER.matches") == 1
                and refs is not None
                and all(
                    fields.get("MPPEER." + k, -1) >= 0 for k in ("c0", "c1", "other")
                )
                and refs
                == 1 + sum(fields["MPPEER." + k] for k in ("c0", "c1", "other"))
                and fields.get("MPPEER.shared") == int(refs > 1)
            )
            target_ok = (
                look.get("cb") == candidate == last.get("state", {}).get("cb")
                and look.get("refs") == look.get("links") == 0
                and look.get("rank") == len(bank_checks)
                and 1 <= len(bank_checks) <= 3
                and candidate is not None
                and candidate <= fields.get("MPREF.highest", -1)
            )
        else:
            source_ok = refs == 1
            target_ok = candidate == fields.get("MPREF.highest")
        if any(k.startswith(("MPPOOL.", "MPBAND.", "MPRESULT.")) for k in fields):
            # The pooled audit logs aggregate counts. A partial band or a
            # previously printed MPBANK cannot qualify a candidate alone.
            selected = fields.get("MPRESULT.selected")
            counts = [
                fields.get(k, -1)
                for k in ("MPPOOL.s1", "MPPOOL.zero", "MPPOOL.excluded")
            ]
            skipped = [
                fields.get("MPRESULT." + k, -1)
                for k in ("busy", "ambiguous", "faulted")
            ]
            checked = fields.get("MPRESULT.checked", -1)
            # #7607 ran the CBAR prefilter but read zero candidate SCTLRs.
            # MPREF covers CB16..125. MPPOOL only covers CB16..120, so
            # never subtract MPREF.unref from 105 to infer exclusions.
            breakdown = True
            if any(k.startswith("MPCLASS.") for k in fields):
                classes = [
                    fields.get("MPCLASS." + k, -1)
                    for k in ("refs", "t0", "t1", "t2", "t3")
                ]
                breakdown = (
                    min(classes) >= 0
                    and sum(classes) == 105
                    and classes[2] == counts[0]
                    and 0 <= counts[1] <= classes[1]
                    and sum(classes) - sum(counts[:2]) == counts[2]
                )
                fields["pool_breakdown_valid"] = breakdown
            complete = (
                fields.get("MPPOOL.first") == 16
                and fields.get("MPPOOL.last") == 120
                and min(counts + skipped) >= 0
                and sum(counts) == 105
                and 0 < checked <= sum(counts[:2])
                and fields.get("MPRESULT.claimed") == 0
                and (
                    (
                        selected == 0
                        and checked == sum(skipped) == sum(counts[:2])
                        and fields.get("MPPLAN.refs") == -252
                    )
                    or (
                        selected is not None
                        and 16 <= selected <= 120
                        and checked == sum(skipped) + 1
                        and fields.get("MPPLAN.refs") == 0
                    )
                )
            )
            filtered_out = (
                fields.get("MPPLAN.refs") == -251
                and counts == [0, 0, 105]
                and fields.get("MPPOOL.first") == 16
                and fields.get("MPPOOL.last") == 120
                and not any(k.startswith(("MPBAND.", "MPRESULT.")) for k in fields)
                and not bank_checks
            )
            fields["pool_scan_complete"] = breakdown and (complete or filtered_out)
            if fields["pool_scan_complete"]:
                fields["pool_banks_examined"] = 0 if filtered_out else checked
            target_ok = (
                target_ok
                and complete
                and breakdown
                and selected == candidate
                and fields.get("shared_with_both_usb_c")
                and fields.get("MPBANK.type") in (0, 1)
            )
        fields["unclaimed_candidate_observed"] = (
            exact
            and source_ok
            and target_ok
            and fields.get("MPPLAN.refs") == 0
            and fields.get("MPPLAN.attached") == 0
            and fields.get("MPBANK.claimed") == 0
            and fields.get("MPREF.cb6links") == 0
            and fields.get("MPBANK.valid") == 1
            and fields.get("MPBANK.enabled") == 0
            and fields.get("MPBANK.fault") == 0
            and fields.get("MPBANK.type") in (0, 1, 2)
            and 16 <= fields.get("MPBANK.cb", -1) < 126
        )
        if (
            fields.get("MPPLAN.refs") == -244
            and "MPBANK.cb" not in fields
            and not bank_checks
        ):
            fields["stopped_before_bank_check"] = True
    route = fields.get("MPPATH.type")
    if route is not None and fields.get("MPPATH.hits", 2) <= 1:
        fields["route"] = {0: "translation", 1: "bypass", 2: "fault"}.get(
            route, "unknown"
        )
    # #7094 recorded only SCTLR and FSR. Keep the old raw route when
    # there is no CBAR evidence. CFCFG is a mode, not FSR.SS.
    context_ok = False
    if route == 0 and "MPCBA.type" in fields:
        expected = {
            "MPPATH.sid": 0x800,
            "MPPATH.hits": 1,
            "MPPATH.slot": 8,
            "MPPATH.cb": 6,
            "MPCB.cb": 6,
            "MPCB.valid": 1,
            "MPCB.enabled": 0,
            "MPCB.fault": 0,
            "MPCBA.cb": 6,
            "MPCBA.valid": 1,
            "MPCBA.type": 1,
            "MPCBA.stalled": 0,
            "MPCBA.eligible": 1,
        }
        nested = fields.get("MPCBA.type") == 3 and "MPS2LINK.index" in fields
        if nested:
            fields["route"] = "nested"
            expected.update(
                {
                    "MPCBA.type": 3,
                    "MPCBA.eligible": 0,  # Original single-bank test
                    "MPS2LINK.valid": 1,
                    "MPS2LINK.vmid16": 0,
                    "MPS2ATTR.valid": 1,
                    "MPS2ATTR.type": 0,
                    "MPS2ATTR.sameTag": 1,
                    "MPS2ATTR.va64": 1,
                    "MPS2ATTR.s2va64": 1,
                    "MPS2.valid": 1,
                    "MPS2.enabled": 0,
                    "MPS2.stalled": 0,
                    "MPS2.fault": 0,
                }
            )
        if all(fields.get(k) == v for k, v in expected.items()) and not (
            fields.get("MPCB.fsr", -1) & 0xC00001FE
        ):
            fields["route"] = "nested" if nested else "bypass_via_cb"
            context_ok = (
                fields.get("MPCBPOST.cb") == 6
                and fields.get("MPCBPOST.valid") == 1
                and fields.get("MPCBPOST.stable") == 1
                and fields.get("MPCBPOST.fault") == 0
                and not (fields.get("MPCBPOST.fsr", -1) & 0xC00001FE)
            )
            if nested:
                index = fields["MPS2LINK.index"]
                fields["both_disabled"] = (
                    0 <= index < 127
                    and index not in (6, 15)
                    and not (fields.get("MPS2.fsr", -1) & 0xC00001FE)
                )
                context_ok = (
                    context_ok
                    and fields["both_disabled"]
                    and fields.get("MPS2POST.valid") == 1
                    and fields.get("MPS2POST.stable") == 1
                    and fields.get("MPS2POST.fault") == 0
                    and fields.get("MPS2POST.stalled") == 0
                    and not (fields.get("MPS2POST.fsr", -1) & 0xC00001FE)
                )
    if "MPTEST.match" in fields:
        fields["command_completed"] = (
            all(
                fields.get("MPTEST." + k) == v
                for k, v in (("db", 1), ("type", 33), ("code", 1), ("match", 1))
            )
            and 1 <= fields.get("MPTEST.events", 0) <= 64
        )
    if "MPSTOP.intact" in fields:
        fields["probe_retired"] = (
            fields.get("MPSTOP.intact") == 1
            and fields.get("MPSTOP.stopped") == 1
            and fields.get("MPSTOP.pinned") == 0
            and fields.get("MPSTOP.gfsr") == 0
            and not (fields.get("MPSTOP.sts", -1) & 0x1C05)
            and not (fields.get("MPSTOP.gsts", -1) & 0x30)
        )
    fields["gate_passed"] = (
        not fields.get("audit_only")
        and fields.get("MPAUDIT.active") == 1
        and fields.get("MPPATH.sid") == 0x800
        and fields.get("MPPATH.hits") == 1
        and fields.get("MPPATH.slot") == 8
        and fields.get("MPPATH.ext") == 0
        and fields.get("MPGATE.host") == 1
        and fields.get("MPGATE.rc") == 0
        and (fields.get("route") == "bypass" or context_ok)
        and fields.get("command_completed") is True
        and fields.get("probe_retired") is True
    )
    # -237 is shared by an enabled second-stage MMU and context faults.
    # Report these independently. An enabled MMU does not tell us where
    # it maps the host page, and a clean pre-DMA FSR is not a DMA test.
    single_page = "MPONE.isolated" in fields or bool(page_checks)
    if (fields.get("MPGATE.rc") == -237 or single_page) and fields.get(
        "route"
    ) == "nested":
        if fields.get("MPS2.valid") == 1:
            if fields.get("MPS2.enabled") in (0, 1):
                fields["s2_translation_enabled"] = bool(fields["MPS2.enabled"])
            fsr = fields.get("MPS2.fsr")
            if fsr is not None and 0 <= fsr < 0xFFFFFFFF:
                fields["s2_fault_seen"] = bool(fsr & 0xC00001FE)
        id0 = fields.get("MPID.id0")
        if id0 is not None and 0 < id0 < 0xFFFFFFFF and id0 & (1 << 30):
            # IHI 0062D.c 4.1.1: ATOSNS is a negative capability.
            fields["atos_supported"] = not bool(id0 & (1 << 26))
        if "MPGATE.rc" in fields and not any(
            k.startswith(("MPTEST.", "MPPROBE.", "MPSTOP.")) for k in fields
        ):
            fields["stopped_before_dma"] = True
    if single_page:
        # One page can only qualify the bounded command. A partial
        # checkpoint must never be promoted to a general host handoff.
        fields["gate_passed"] = False
        fields["page_checks"] = page_checks
        shift = fields.get("MPFMT.shift")
        level = fields.get("MPPAGE.level")
        geometry = {
            (12, 1): 1,
            (12, 2): 2,
            (12, 3): 6,
            (16, 2): 1,
            (16, 3): 2,
        }
        n = geometry.get((shift, level))
        checks = (
            n is not None
            and 32 <= fields.get("MPFMT.bits", 0) <= 36
            and fields.get("MPFMT.first") == (1 if shift == 12 else 2)
            and [e.get("passes") for e in page_checks] == [1, 6]
            and all(
                e.get("rc") == 0
                and e.get("sub") == 4
                and e.get("entries") == n
                and e.get("level") == level
                and e.get("shift") == shift
                for e in page_checks
            )
        )
        fields["single_page_verified"] = (
            checks
            and not fields.get("audit_only")
            and fields.get("route") == "nested"
            and fields.get("s2_translation_enabled") is True
            and fields.get("s2_fault_seen") is False
            and fields.get("probe_retired") is True
            and fields.get("command_completed") is True
            and all(
                fields.get(k) == v
                for k, v in {
                    "MPONE.isolated": 1,
                    "MPONE.begin": 1,
                    "MPONE.host": 0,
                    "MPONE.pages": 1,
                    "MPONE.limit": 1,
                    "MPAUDIT.active": 0,
                    "MPPATH.sid": 0x800,
                    "MPPATH.slot": 8,
                    "MPPATH.cb": 6,
                    "MPPATH.ext": 0,
                    "MPPATH.hits": 1,
                    "MPID.gfsr": 0,
                    "MPCB.valid": 1,
                    "MPCB.enabled": 0,
                    "MPCB.fault": 0,
                    "MPS2LINK.index": 126,
                    "MPS2LINK.valid": 1,
                    "MPS2ATTR.sameTag": 1,
                    "MPS2ATTR.type": 0,
                    "MPS2ATTR.va64": 1,
                    "MPS2ATTR.s2va64": 1,
                    "MPPROBE.page": 1,
                    "MPPROBE.wc": 1,
                    "MPCBPOST.cb": 6,
                    "MPCBPOST.valid": 1,
                    "MPCBPOST.stable": 1,
                    "MPCBPOST.fault": 0,
                    "MPS2POST.valid": 1,
                    "MPS2POST.stable": 1,
                    "MPS2POST.fault": 0,
                    "MPGATE.host": 0,
                    "MPGATE.rc": 0,
                }.items()
            )
            and all(
                not (fields.get(k + ".fsr", -1) & 0xC00001FE)
                for k in ("MPCB", "MPS2", "MPCBPOST", "MPS2POST")
            )
            and "GK3USB cover isolated=1 stage=4 host=0" in events
            and not any("cover stage=5" in e or "report truncated" in e for e in events)
        )
    return fields


def panic_reports(critical):
    """Preserve the original caller even when the FP chain is absent or short."""
    reports = []
    for seq, ms, kind, text in critical:
        if kind != 3:
            continue
        caller = re.match(r"PANIC caller (0x[0-9a-fA-F]{1,16})\b", text)
        trace = re.search(
            r"^GK3BT n=([0-8])((?: 0x[0-9a-fA-F]{1,16}){0,8})$", text, re.MULTILINE
        )
        irq = re.search(r"^GK3CoverIRQ (.+)$", text, re.MULTILINE)
        frames = trace[2].split() if trace else None
        reports.append(
            {
                "seq": seq,
                "ms": ms,
                "caller": caller[1] if caller else None,
                "return_addresses": frames
                if trace and len(frames) == int(trace[1])
                else None,
                "cover_irq": {
                    k: int(v) for k, v in re.findall(r"(\w+)=([0-9]{1,10})\b", irq[1])
                }
                if irq
                else None,
            }
        )
        # MPBOOT is an earlier, complete hardware readback. MPIO/MPDMA
        # are cumulative counters copied during panic. Never assign the
        # panic timestamp to register reads or infer RUN from a write.
        activation = mp_registers(text)
        if activation:
            activation.update(controller_bits(activation, "MPBOOT"))
            sampled = activation.get("MPBOOT.ms")
            if sampled and sampled <= ms:
                activation["sample_age_ms"] = ms - sampled
            reports[-1]["cover_activation"] = activation
    return reports


def resolve_frames(reports, sha):
    """Map arm64 LR-4 to the nearest symbol in this exact local fileset."""
    from device_abi import LLVM, macho

    require(re.fullmatch(r"[0-9a-f]{64}", sha), "invalid panic kernel digest")
    kernel = R / ".build/native" / sha / "kernel.macho"
    require(digest(kernel) == sha, "panic kernel digest mismatch")
    image = kernel.read_bytes()
    segments = []
    for command, pos, _ in macho(image)["commands"]:
        if command == 0x19:  # LC_SEGMENT_64
            base, _, _, size, _, prot = struct.unpack_from("<QQQQII", image, pos + 24)
            if prot & 4:
                segments.append((base, base + size))
    del image
    nm = subprocess.check_output(
        [LLVM / "llvm-nm", "-C", "--defined-only", kernel], text=True
    )
    symbols = {
        int(addr, 16): name
        for addr, name in re.findall(
            r"^([a-f0-9]{16}) [aAsStT] (.+)$", nm, re.MULTILINE
        )
    }
    keys = sorted(symbols)
    for report in reports:
        report["kernel_sha256"] = sha
        report["call_sites"] = sites = []
        for lr in [report["caller"], *(report["return_addresses"] or [])]:
            if not lr:
                continue
            pc = int(lr, 16) - 4
            if pc < 0 or pc & 3:
                continue
            frame = {"pc": hex(pc)}
            sites.append(frame)
            index = bisect.bisect_right(keys, pc)
            if index:
                addr = keys[index - 1]
                if any(start <= addr <= pc < end for start, end in segments):
                    frame["nearest_symbol"] = symbols[addr]
                    frame["offset"] = hex(pc - addr)


def decode(path, after=0, d31=False, selected=None):
    boots, bad = records(path.read_bytes())
    require(boots, "no intact records")
    latest = max(boots)
    if d31:
        boots = {
            boot: rows
            for boot, rows in boots.items()
            if any(
                (kind == 1 and body.startswith(HEADERS))
                or (kind == 5 and body.startswith(HUD_STARTS))
                for _, _, _, kind, body in rows
            )
        }
        require(
            boots,
            "No native test boot record in GK3LOG. An early failure before NVMe registration would leave no record.",
        )
    boot = max(boots) if selected is None else selected
    require(boot in boots, "selected boot absent from this journal")
    rows = boots[boot]
    require(boot > after, "No new boot in the journal")
    console = bytearray()
    hud = []
    critical = []
    cursor = 0
    discontinuities = []
    for seq, ms, off, kind, body in rows:
        if kind == 2:
            if off != cursor:
                discontinuities.append([seq, cursor, off])
                console.extend(
                    f"\n[GK3 missing or reordered bytes {cursor}..{off}]\n".encode()
                )
            console.extend(body)
            cursor = off + len(body)
        elif kind == 5:
            hud.append((ms, body.decode(errors="replace")))
        elif kind in (3, 4):
            critical.append((seq, ms, kind, body.decode(errors="replace")))

    def first(pattern):
        return next((ms for ms, txt in hud if re.search(pattern, txt)), None)

    session = []
    frames = []
    for ms, body in hud:
        if m := re.search(r"WS (\d+) login (\d+) Finder (\d+) Dock (\d+)", body):
            session.append([ms, *map(int, m.groups())])
        if m := re.search(
            r"GOP accepted=(\d+) rejected=(\d+) transfer=(\d+) result=([a-fA-F0-9]+) copies=(\d+)",
            body,
        ):
            frames.append(
                [ms, int(m[1]), int(m[2]), int(m[3]), int(m[4], 16), int(m[5])]
            )
    # Only contiguous snapshots from the same WindowServer and Finder PIDs.
    # This is an observation interval, not evidence of login UI responsiveness.
    continuous = 0
    begin = None
    previous = None
    for sample in session:
        if not sample[1] or not sample[3] or not sample[4]:
            begin = None
        elif (
            begin is None
            or sample[0] - previous[0] not in range(1, 16001)
            or sample[1:] != previous[1:]
        ):
            begin = sample[0]
        if begin is not None:
            continuous = max(continuous, sample[0] - begin)
        previous = sample
    mount_failure = next(
        (
            line
            for _, _, kind, text in critical
            if kind == 3
            for line in text.splitlines()
            if line.startswith("GK3Mount ")
        ),
        None,
    )
    # Dedicated GPU records and the kernel console carry the same messages.
    # Keep them separate from the desktop sampling interval.
    events = list(
        dict.fromkeys(
            s
            for s in [
                *re.findall(r"GK3GPU [^\r\n]+", console.decode(errors="replace")),
                *(line.strip() for _, line in hud if line.startswith("GK3GPU ")),
            ]
        )
    )
    submitted = completed = None
    verified = False
    # D33.4 predated TrustCleared. PAS=5 there meant no SCM operation.
    cleared = any(
        re.fullmatch(
            r"GK3GPU CP init submitted=1 completed=1, SECVID_TRUST_CNTL [01]->0", line
        )
        for line in events
    )
    legacy = rows[0][4].startswith(b"Gaokun3 D33.4 ")
    trust = None
    for line in events:
        status = re.fullmatch(
            r"GK3GPU status=0 step=17 detail=0 RSC=9/0 HFI=c6 load=8 PAS=([56]) smc=0 svc=0 irq=0",
            line,
        )
        if status:
            if cleared and status[1] == ("5" if legacy else "6"):
                trust = "TrustCleared"
            elif not legacy and status[1] == "5" and not cleared:
                trust = "Verified"
        match = re.fullmatch(
            r"GK3GPU submitted=(\d+) completed=(\d+) init=(\d+) trial=(\d+) seen=(\d+) errors=(\d+)/(\d+)/(\d+) verified=([01])",
            line,
        )
        if match:
            submitted, completed, init, trial, seen, src, dst, guard, ok = map(
                int, match.groups()
            )
            verified = bool(
                ok
                and submitted == completed > 0
                and completed == trial == seen
                and trial > init > 0
                and not (src or dst or guard)
            )

    # Keep the resolved lease and TTBR readback separate: the latter only
    # exists after both banks are programmed, starting in D34.2.
    def asid_pair(pattern):
        matches = {
            tuple(map(int, m.groups()))
            for line in events
            if (m := re.fullmatch(pattern, line))
        }
        return list(matches.pop()) if len(matches) == 1 else None

    asids = asid_pair(
        r"GK3GPU MMU slots=.+ CB=0,1 asid=(\d+),(\d+) PA=36 CR0=[a-fA-F0-9]+"
    )
    live = asid_pair(r"GK3GPU ASID readback CB0=(\d+) CB1=(\d+)")
    release = STARTS.get(rows[0][4], "")
    needs_readback = release in ("D34.2", "D34.3") or (
        release in VARIANTS.values() or release in ("D37", "D38")
    )
    matched = bool(
        asids
        and live == asids
        and asids[0] != asids[1]
        and all(0 < n < 256 for n in asids)
    )
    perf = performance(hud)
    samples = perf["samples"]
    transitions = [
        {"ms": ms, "phase": body.splitlines()[0].strip().removeprefix("GK3Power: ")}
        for ms, body in hud
        if body.startswith("GK3Power: ")
    ]
    summary = {
        "startup_markers": re.findall(
            r"GK3(?:Power|SMP): [^\r\n]+", console.decode(errors="replace")
        ),
        "power_transitions": transitions,
        "shutdown_timeout_ms": next(
            (
                ms
                for _, ms, kind, text in critical
                if kind == 3 and "Halt/Restart Timed Out" in text
            ),
            None,
        ),
        "last_performance_sample": samples[-1] if samples else None,
        "touch_intervals": [v for v in perf["intervals"] if v["reports"]],
        "a690_events": events,
        "gpu_asids": asids,
        "gpu_asid_readback": live,
        "windowserver_abort_pids": [
            int(pid)
            for pid in re.findall(
                rb"exit: pid (\d+) WindowServer status 0x6\b", console
            )
        ],
        "a690_submitted": submitted,
        "a690_completed": completed,
        "a690_trust": trust,
        "pm4_observed": bool(
            trust
            and (not needs_readback or matched)
            and "GK3GPU GMU HFI ack=c6 GX=1" in events
            and "GK3GPU provider result=0" in events
            and not any(e.startswith("GK3GPU fault CB") for e in events)
            and not bad
            and verified
            and not discontinuities
            and rows[-1][0] - boot + 1 == len(rows)
            and rows[0][3] == 1
            and release.startswith(
                ("D32", "D33", "D34", "D35", "D36", "D37", "D38", "D39")
            )
        ),
        "panic_mount_state": mount_failure,
        "root_device_seen": b"Got boot device =" in console,
        "apfs_systemos_checkpoint_seen": b"disk0s7 stable checkpoint" in console,
        "boot_media_events": re.findall(
            r"GK3Media: p[789] state=\d+ wait_us=\d+", console.decode(errors="replace")
        ),
        "latest_boot": latest,
        "same_desktop_pids_observed_ms": continuous if session else None,
        "last_swap_accepted": frames[-1][1] if frames else None,
        "last_swap_rejected": frames[-1][2] if frames else None,
        "last_transfer_status": frames[-1][4] if frames else None,
        "last_completed_cpu_copies": frames[-1][5] if frames else None,
        "first_dock_ms": first(r"Dock [1-9]"),
        "first_copy_ms": first(r"copies=[1-9]"),
        "last_session_pids": session[-1][1:] if session else None,
        "preempt_timeout": any(
            "preemption disable timeout" in msg for _, _, _, msg in critical
        ),
        "preempt_windows": sorted(
            set(
                re.findall(
                    r"^cpu[0-7] #.*?net=\d+ enter=.*$",
                    "\n".join(
                        [text for _, text in hud] + [text for _, _, _, text in critical]
                    ),
                    re.MULTILINE,
                )
            )
        ),
        "sha256": digest(path),
        "boot": boot,
        "first_seq": rows[0][0],
        "last_seq": rows[-1][0],
        "start": rows[0][4].decode(errors="replace") if rows[0][3] == 1 else None,
        "last_ms": rows[-1][1],
        "records": len(rows),
        "missing_records": rows[-1][0] - boot + 1 - len(rows),
        "invalid_slots": bad,
        "console_discontinuities": discontinuities,
        "panics": sum(k == 3 for _, _, k, _ in critical),
        "resets": sum(k == 4 for _, _, k, _ in critical),
        "hud_samples": len(hud),
        "first_windowserver_ms": first(r"WS [1-9]"),
        "first_login_ms": first(r"login [1-9]"),
        "first_finder_ms": first(r"Finder [1-9]"),
        "last_hud": hud[-1][1] if hud else None,
    }
    summary["a690_verified"] = summary["pm4_observed"] and not critical
    if release.startswith(("D34", "D35", "D36", "D37", "D38", "D39")):
        gpu = desktop_evidence(samples, events, summary)
        gpu["verified"] = gpu["rendering_observed"] and not critical
        summary["desktop_gpu"] = gpu
        if wifi := wifi_probe_evidence(hud):
            summary["wifi_w1"] = wifi
        if probe := se6_evidence(hud):
            summary["spi_se6"] = probe
        if pf := preflight_evidence(perf["samples"]):
            summary["gpu_preflight"] = pf
        summary["presentation"] = presentation_summary(summary, perf)
        cache_scope = cache_scope_evidence(perf, summary["first_finder_ms"])
        if cache_scope is not None:
            summary["gpu_cache_scope"] = cache_scope
        telemetry = gpu_telemetry(perf, summary["first_finder_ms"])
        if telemetry is not None:
            summary["gpu_telemetry"] = telemetry
        control = dcvs_evidence(samples, hud)
        if control is not None:
            summary["gpu_dcvs"] = control
        summary["shared_va"] = shared_va_evidence(console, events, samples)
    if release.startswith(("D36", "D37", "D38", "D39")):
        summary["usb"] = usb_evidence(
            console,
            hud,
            batched=release in (VARIANTS["usb-report"], "D37", "D38", "D39"),
        )
        summary["smp_online"] = [
            int(n)
            for n in re.findall(rb"GK3SMP: cpu=(\d+) online step=7 psci=0\b", console)
        ]
        summary["all_secondaries_observed"] = (
            summary["smp_online"] == list(range(1, 7))
            and b"GK3SMP: scheduler ready, secondary init count=6" in console
        )
    if release in ("D38", "D39"):
        last = summary["last_performance_sample"] or {}
        # Console records can stop well before the periodic HUD. Absence
        # of a name in the remaining text cannot rule out process exits.
        summary["wallpaper"] = {
            "console_last_ms": max((r[1] for r in rows if r[3] == 2), default=None),
            "console_mentions": sum(
                bool(
                    re.search(
                        rb"Wallpaper|IdleScreen|Screen.?Saver|Aerial",
                        row,
                        re.IGNORECASE,
                    )
                )
                for row in console.splitlines()
            ),
            "gpu_opens_global": last.get("GPU.opens"),
            "gpu_closes_global": last.get("GPU.closes"),
            **{k[5:]: v for k, v in last.items() if k.startswith("WALL.")},
        }
        summary["parallel"] = {
            k: v
            for k, v in last.items()
            if k.partition(".")[0] in {"PAR", "MEM", "BO", "PROBE", "PHASE", "A2"}
        }
    if release in ("D37", "D38", "D39"):
        last = summary["last_performance_sample"] or {}
        summary["peripherals"] = {
            group: {
                key.split(".", 1)[1]: v
                for key, v in last.items()
                if key.startswith(group + ".")
            }
            for group in ("BL", "EC", "BTN", "COVER", "HID", "PAD", "OSK")
            if group != "OSK" or "OSK.mode" in last
        }
        summary["cover_steps"] = [
            e for e in summary["usb"]["events"] if e.startswith("GK3USB cover ")
        ]
    if release == "D39":
        if osk := login_keyboard_evidence(console, hud):
            summary["login_keyboard"] = osk
        summary["panic_reports"] = panic_reports(critical)
        if qualification := mp_qualification(summary["usb"]["events"]):
            summary["mp_qualification"] = qualification
        runtime = cover_runtime(hud, samples)
        if runtime:
            summary["cover_runtime"] = runtime
            summary["cover_isolated_ms"] = first(
                r"(?m)^GK3USB cover isolated=1 stage=4 host=0$"
            )
        # A panic may precede the next two-second sample. Preserve the
        # source and units of each snapshot; the maxima can be independent.
        snapshots = []
        for _, ms, _, kind, body in rows:
            if kind not in (3, 5):
                continue
            match = re.search(
                rb"^PMAP batches=(\d+) cuts=(\d+) toLockTicks=(\d+) scanTicks=(\d+) singleTicks=(\d+)$",
                body,
                re.MULTILINE,
            )
            if match:
                count, cuts, lock, scan, single = map(int, match.groups())
                snapshots.append(
                    {
                        "ms": ms,
                        "source": "panic" if kind == 3 else "sample",
                        "batches": count,
                        "cuts": cuts,
                        "to_lock_max_ticks": lock,
                        "scan_max_ticks": scan,
                        "single_max_ticks": single,
                    }
                )
        if snapshots:
            summary["pmap_removal"] = snapshots

        # Stage 5 records only that the controller accepted start().
        # Keep actual input and successful authentication separate.
        def first_value(key, test):
            return next(
                (row["ms"] for row in samples if key in row and test(row[key])), None
            )

        summary["cover_input"] = {
            "host_started_ms": first(r"(?m)^GK3USB cover stage=5 rc=0$")
            or first_value("COVER.stage", lambda v: v == 5),
            "interface2_ms": first_value("HID.ifs", lambda v: v & 4),
            "keyboard_reports_ms": first_value("HID.kb", bool),
            "touchpad_frames_ms": first_value("PAD.raw", bool),
            "pointer_reports_ms": first_value("HID.pad", bool),
            "scroll_reports_ms": first_value("PAD.wheel", bool),
            "click_edges_ms": first_value("PAD.click", bool),
        }
        summary["scanout"] = {
            k[5:]: v for k, v in last.items() if k.startswith("SCAN.")
        }
        summary["first_observed_ms"] = {
            key: first_value(key, bool)
            for key in (
                "SCAN.blank",
                "SCAN.rejected",
                "SCAN.bga",
                "SCAN.badFmt",
                "SCAN.ahead",
                "SCAN.afterGate",
                "SCAN.duringCopy",
                "SCAN.reuse",
                "WALL.nonzero",
                "WALL.denied",
                "COVER.spurious",
                "COVER.fallback",
                "COVER.unhandled",
                "COVER.nc",
                "COVER.reject",
                "OSK.agent",
                "OSK.assist",
            )
            if key in last
        }
    if release.startswith(("D35", "D37", "D38", "D39")):
        last = summary["last_performance_sample"] or {}
        bound = last.get("DIGIT.bound") == 1 and last.get("TP.match") == 1
        summary["touch_digitizer"] = {
            "transport": {1: "I2C", 2: "GPIO-SPI"}.get(
                last.get("DIGIT.bus"), "unknown"
            ),
            "display_bound": bound,
            "peak_fingers": last.get("DIGIT.peak"),
            "multiple_contacts_observed": bool(
                bound
                and last.get("DIGIT.peak", 0) >= 2
                and last.get("TP.hid", 0) > 0
                and last.get("TPERR.hid") == 0
            ),
            "valid_scans": last.get("DIGIT.raw"),
            "rejected_scans": last.get("DIGIT.bad"),
            "last_scan_us": last.get("DIGIT.us"),
            "firmware_resets": last.get("DIGIT.fw"),
        }
    return summary, console, hud, critical


def main():
    os.umask(0o077)
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("file", nargs="?", type=Path)
    p.add_argument("--after", type=int, default=0)
    p.add_argument(
        "--kernel-sha256", help="Exact deployed kernel for arm64 panic symbol lookup"
    )
    p.add_argument(
        "--boot", type=int, help="Select a recorded boot ID in a multi-boot log"
    )
    p.add_argument(
        "--d31",
        action="store_true",
        help="Require a boot of the rebuilt physical kernel",
    )
    a = p.parse_args()
    file = a.file or max((R / ".local/backups").glob("D30-Screen-*/GK3LOG.BIN"))
    try:
        summary, console, hud, critical = decode(file, a.after, a.d31, a.boot)
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc
    if a.kernel_sha256 and summary.get("panic_reports"):
        try:
            resolve_frames(summary["panic_reports"], a.kernel_sha256)
        except (OSError, ValueError, subprocess.CalledProcessError) as exc:
            print("Symbol lookup unavailable", exc)
    out = R / ".local/journal" / f"{summary['boot']}-{summary['sha256'][:12]}"
    out.mkdir(parents=True, exist_ok=True)
    (out / "performance.json").write_text(json.dumps(performance(hud), indent=2) + "\n")
    (out / "console.log").write_bytes(console)
    (out / "hud.log").write_text("".join(f"{ms}\n{body}\n" for ms, body in hud))
    (out / "critical.json").write_text(json.dumps(critical, indent=2) + "\n")
    (out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print("Verified boot", summary["boot"], "through", summary["last_ms"], "ms", out)
    print(
        "Panics",
        summary["panics"],
        "missing",
        summary["missing_records"],
        "bad CRC or layout",
        len(summary["invalid_slots"]),
    )
    print("First observed Finder", summary["first_finder_ms"], "ms")
    if summary["latest_boot"] != summary["boot"]:
        print(
            "Warning: selected older native record. Latest boot", summary["latest_boot"]
        )
    if (
        summary.get("last_performance_sample", None)
        and "TP.ready" in summary["last_performance_sample"]
    ):
        print("Last desktop data", summary["last_performance_sample"])
        print("Intervals with HID reports", len(summary["touch_intervals"]))
    if summary["last_session_pids"]:
        print(
            "WindowServer/login/Finder/Dock",
            summary["last_session_pids"],
            "same desktop PIDs observed (ms)",
            summary["same_desktop_pids_observed_ms"],
        )
        print(
            "GOP accepted/rejected",
            summary["last_swap_accepted"],
            summary["last_swap_rejected"],
            "completed CPU copies",
            summary["last_completed_cpu_copies"],
        )
    for event in summary["a690_events"]:
        print(event)
    if summary["power_transitions"] or summary["shutdown_timeout_ms"]:
        print(
            "Power transitions",
            summary["power_transitions"],
            "shutdown timeout ms",
            summary["shutdown_timeout_ms"],
        )
    if summary["a690_events"]:
        print(
            "ASID lease", summary["gpu_asids"], "hardware", summary["gpu_asid_readback"]
        )
        print("WindowServer abort PIDs", summary["windowserver_abort_pids"])
        print(
            "A690 PM4 observed",
            summary["pm4_observed"],
            "clean run",
            summary["a690_verified"],
            summary["a690_trust"],
        )
    if "desktop_gpu" in summary:
        gpu = summary["desktop_gpu"]
        print(
            "WindowServer hardware rendering observed",
            gpu["rendering_observed"],
            "clean run",
            gpu["verified"],
            "consecutive intervals",
            gpu["consecutive_intervals"],
            "fault samples",
            len(gpu["fault_ms"]),
        )
        print("Presentation", summary["presentation"])
        if "wifi_w1" in summary:
            print("Wi-Fi W1 read-only PCIe probe", summary["wifi_w1"])
        if "spi_se6" in summary:
            print("SE6 read-only survey", summary["spi_se6"])
        if "gpu_preflight" in summary:
            print("GPU pool preflight", summary["gpu_preflight"])
        if "gpu_cache_scope" in summary:
            print("A2b import maintenance", summary["gpu_cache_scope"])
        if "gpu_telemetry" in summary:
            print("A1 GPU counters", summary["gpu_telemetry"])
        if "gpu_dcvs" in summary:
            print("A1 GPU votes", summary["gpu_dcvs"])
        print("Shared kernel VA", summary["shared_va"])
    if "usb" in summary:
        print(
            "SMP online markers",
            summary["smp_online"],
            "USB survey complete",
            summary["usb"]["complete"],
        )
        for line in summary["usb"]["events"]:
            print(line)
    if "cover_input" in summary:
        print("Cover input observations", summary["cover_input"])
    if "mp_qualification" in summary:
        mp = summary["mp_qualification"]
        print("MP route and first command", mp)
        if "single_page_verified" in mp:
            print(
                "MP isolated one-page command verified",
                mp["single_page_verified"],
                "host not qualified",
            )
        if mp.get("audit_only"):
            print(
                "MP isolated audit, inactive tables verified",
                mp["inactive_tables_verified"],
                "unclaimed candidate observed",
                mp["unclaimed_candidate_observed"],
            )
            if mp.get("pool_banks_examined") == 0:
                print(
                    "MP descriptor filter excluded all candidates. No candidate enable bits were checked."
                )
        if mp.get("stopped_before_dma"):
            print(
                "MP guard stopped before DMA, no command attempted.",
                "S2 enabled",
                mp.get("s2_translation_enabled"),
                "S2 fault",
                mp.get("s2_fault_seen"),
                "ATOS supported",
                mp.get("atos_supported"),
            )
    if "login_keyboard" in summary:
        print(
            "Login keyboard files and processes (input unverified)",
            summary["login_keyboard"],
        )
    if summary.get("cover_runtime"):
        print(
            "MP isolated at ms",
            summary["cover_isolated_ms"],
            "last snapshot",
            summary["cover_runtime"][-1],
        )
    if summary.get("pmap_removal"):
        print("Last user unmap measurements", summary["pmap_removal"][-1])
    if "parallel" in summary:
        print("Parallel work and GPU costs", summary["parallel"])
    if "peripherals" in summary:
        print("Board peripherals", summary["peripherals"])
    if "touch_digitizer" in summary:
        print("Touch digitizer", summary["touch_digitizer"])
    if critical:
        print("First panic or reset", critical[0][3][:320])
    for panic in summary.get("panic_reports", []):
        if "cover_activation" in panic:
            print("MP activation before panic", panic["cover_activation"])
        for site in panic.get("call_sites", []):
            print("Panic call site", site)


if __name__ == "__main__":
    main()
