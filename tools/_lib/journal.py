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
        # Older four-row snapshots have neither suffix. A dash means the
        # probe stopped before the second read, not a sampled link-down.
        rows[2], has_link, lnk2 = rows[2].partition(" lnk2=")
        rows[3], has_debug, d1 = rows[3].partition(" d1=")
        values = {}
        link_ok = True
        if has_debug or has_link:
            pair = re.fullmatch(r"([a-fA-F0-9]{1,8})/([a-fA-F0-9]{1,8}|-)", d1)
            if not pair or bool(has_link) != (pair[2] != "-"):
                return report
            values["debug1"] = int(pair[1], 16)
            link_ok = False
            if has_link:
                if not re.fullmatch(r"[a-fA-F0-9]{1,4}", lnk2):
                    return report
                values["link_after"] = int(lnk2, 16)
                values["debug1_after"] = int(pair[2], 16)
                link_ok = (
                    all(values[key] & 0x20000010 == 0x10 for key in ("debug1", "debug1_after"))
                    and values["link_after"] & 0x3F0 != 0 and not values["link_after"] & 0x800
                )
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
        if "debug1_after" in values:
            report["debug1_xor"] = values["debug1"] ^ values["debug1_after"]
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
            report["end"] == "ready" and link_ok and v["tempAtu"] == 0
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


_W3_BARE_ENDS = {
    # Setup stops, policy refusal and explicit link loss carry no register payload.
    "ep-active", "bar-range", "dma-alloc", "dma-va", "pa-alloc",
    "dma-segs", "bhie-vec", "mmio-map", "atu-enable", "link-lost",
    "fw-policy", "owner-alloc", "owner", "rx-alloc", "watch-map", "wc-transport",
    "wc-pool", "board-file", "m3-file", "bme-guard", "msi-cap", "msi-sink",
    "msi-readback", "ipcr-layout", "boot-event", "boot-fault", "stopped",
}
_W3_TERMINAL_ENDS = {
    "ok", "timeout", "bhi-err", "bhie-err", "rddm", "syserr", "fail",
    "bhie-fail", "amss-timeout",
}
_W3_FW_FAILS = {
    "open", "size", "pages", "alloc", "read", "dma-alloc", "dma-va",
    "ws-alloc", "dev-open", "fat-bpb", "fat-miss", "fat-size", "fat-chain",
    "fat-io",
}
_W3_SMMU_FAILS = {
    # Labels returned by gaokun_wifi_smmu_attach_raw and attachWifi.
    "ep-active", "bad-pages", "locked", "already-attached", "nvme-not-ready",
    "nvme-segs", "tbl-alloc", "tbl-segs", "buf-alloc", "smmu-map",
    "wifi-not-quiescent", "smmu-not-live", "smmu-gerror", "smmu-owner",
    "smmu-cerq", "smmu-cerr", "smmu-qfull", "smmu-busy", "smmu-sync",
    "wifi-busy", "wifi-smmu-pages", "nvme-inventory", "smmu-id",
    "wifi-not-attached", "dma-attrs",
}


def _w3_u(value, bits, base=10, signed=False):
    limit = 1 << bits
    value = int(value, base)
    if signed:
        return value if -(limit // 2) <= value < limit // 2 else None
    return value if 0 <= value < limit else None


def _w3_known_end(end):
    if end in _W3_BARE_ENDS or end in _W3_TERMINAL_ENDS:
        return True
    if end in ("already-amss", "no-sbl", "layout"):
        return True
    if re.fullmatch(r"(?:probe|bhi)-\d{1,10}", end):
        return True
    if end.startswith("fw-") and end[3:] in _W3_FW_FAILS:
        return True
    return end.startswith("smmu-") and end[5:] in _W3_SMMU_FAILS


def _w3_event_diagnostic(line, w3=None):
    """Decode only the paired W3EV row shape; never echo unrecognized text.

    Single-event rows keep their original contract. Aggregate counts are
    accepted only when they agree with the complete paired W3MHI row.
    """
    if line == "W3EV unavailable":
        return {"status": "unavailable"}
    hit = re.fullmatch(
        r"W3EV id=([0-9a-fA-F]{1,8}) owner=(wifi|nvme|other) "
        r"region=(ctrl|fw|out|na) rw=(r|w|na) s2=([01]) stall=([01])",
        line,
    )
    if hit:
        return {
            "status": "observed", "id": int(hit[1], 16), "owner": hit[2],
            "region": hit[3], "rw": hit[4], "s2": int(hit[5]),
            "stall": int(hit[6]),
        }
    hit = re.fullmatch(
        r"W3EV id=([0-9a-fA-F]{1,8}) owner=(wifi|nvme|other) "
        r"region=(ctrl|fw|out|na) rw=(r|w|na) s2=([01]) stall=([01]) "
        r"count=(0|[1-9][0-9]?)/(0|[1-9][0-9]?)/(0|[1-9][0-9]?) "
        r"mixed=([01])",
        line,
    )
    invalid = {"status": "invalid"}
    if not hit or w3 is None or not w3["complete"]:
        return invalid
    before, after = w3["fields"].get("evt_before"), w3["fields"].get("evt_after")
    if type(before) is not int or type(after) is not int:
        return invalid
    owners = ("wifi", "nvme", "other")
    counts = tuple(int(value) for value in hit.groups()[6:9])
    total = sum(counts)
    if (
        not 2 <= total <= 64
        or not 0 <= before < after <= 64
        or after - before != total
        or hit[2] != next(owner for owner, count in zip(owners, counts) if count)
        or (hit[10] == "0" and sum(count > 0 for count in counts) != 1)
    ):
        return invalid
    return {
        "status": "observed", "id": int(hit[1], 16), "owner": hit[2],
        "region": hit[3], "rw": hit[4], "s2": int(hit[5]),
        "stall": int(hit[6]), "counts": dict(zip(owners, counts)),
        "mixed": int(hit[10]),
    }


def _w3_paging_diagnostic(line, w3):
    """Decode only a same-sample W3PG row; never echo unrecognized text."""
    if line == "W3PG unavailable":
        return {"status": "unavailable"}
    hit = re.fullmatch(
        r"W3PG mode=(1|2|3|4|5) rw=(0|330|8|338|361) "
        r"writes=(0|[1-9][0-9]?) hits=(0|[1-9][0-9]?) "
        r"min=(0|[1-9][0-9]{0,3}) max=(0|[1-9][0-9]{0,3})", line,
    )
    invalid = {"status": "invalid"}
    if not hit:
        return invalid
    mode, rw, writes, hits, low, high = map(int, hit.groups())
    if (mode, rw) not in ((1, 0), (2, 330), (3, 8), (4, 338), (5, 361)):
        return invalid
    # A span from PHDR14 to the tail need not touch any intervening page.
    ranges = {1: ((857, 1186),), 2: ((857, 1186),), 3: ((1210, 1217),),
              4: ((857, 1186), (1210, 1217)), 5: ((857, 1217),)}[mode]
    ends = {low, high}
    hit_ends = sum(any(lo <= page <= hi for lo, hi in ranges) for page in ends)
    intersects = any(low <= hi and high >= lo for lo, hi in ranges)
    inside = any(lo <= low <= high <= hi for lo, hi in ranges)
    if (
        not 0 <= hits <= writes <= 64
        or not 0 <= low <= high <= 1217
        or (writes == 0 and not (hits == 0 and low == high == 0))
        or (hits and not intersects)
        or (hits < writes and inside)
        or (writes and (hits < hit_ends or writes - hits < len(ends) - hit_ends))
    ):
        return invalid
    event = w3["event_diagnostic"]
    if event is None:
        if not (w3["complete"] and writes == 0 and w3["fields"].get("evt_before") == 0 and w3["fields"].get("evt_after") == 0):
            return invalid
    elif event.get("status") == "observed":
        wifi = event["counts"].get("wifi") if "counts" in event else (1 if event["owner"] == "wifi" else 0)
        if type(wifi) is not int or not 0 <= wifi <= 64 or writes > wifi:
            return invalid
    else:
        return invalid
    return {"status": "observed", "mode": mode, "rw": rw, "writes": writes, "hits": hits, "min": low, "max": high}

def _w4_event_diagnostic(line, ipcr):
    """One terminal batch. Check the owner priority used by observeNewEvents."""
    invalid = {"status": "invalid"}
    before, after = ipcr["evt_before"], ipcr["evt_after"]
    if (ipcr["end"] != "quarantine" or ipcr["phase"] != 6 or not ipcr["error"]
            or ipcr["qmi"]["ready"] or before >= after):
        return invalid
    if line == "W4EV unavailable":
        return {"status": "unavailable"}
    hit = re.fullmatch(
        r"W4EV id=([0-9a-f]{1,2}) owner=(wifi|nvme|other) "
        r"region=(na|zero|below-base|bhi|fw-ro|fw-rw|transport-ro|transport-rw|m3-ro|"
        r"align-gap|qmi-ddr|qmi-cal|qmi-other|qmi-pad|pool-spare|above-pool) "
        r"read=([01]) s2=([01]) stall=([01]) "
        r"count=(0|[1-9][0-9]?)/(0|[1-9][0-9]?)/(0|[1-9][0-9]?) mixed=([01])", line)
    if not hit or len(line) >= 96 or after > 64:
        return invalid
    event_id, owner, region = int(hit[1], 16), hit[2], hit[3]
    read, s2, stall, wifi, nvme, other, mixed = map(int, hit.groups()[3:])
    total = wifi + nvme + other
    known = 0x10 <= event_id <= 0x13
    if (not event_id or total != after - before
            or owner != ("wifi" if wifi else "nvme" if nvme else "other")
            or (mixed and total == 1) or (not mixed and sum(bool(n) for n in (wifi, nvme, other)) > 1)
            or (region != "na" and (not known or owner != "wifi" or s2))):
        return invalid
    names = {0x10: "F_TRANSLATION", 0x11: "F_ADDR_SIZE", 0x12: "F_ACCESS", 0x13: "F_PERMISSION"}
    return dict(status="observed", id=event_id, name=names.get(event_id), owner=owner,
                region=region, read=read, rw=("r" if read else "w") if known else "na",
                s2=s2, stall=stall, counts=dict(wifi=wifi, nvme=nvme, other=other), mixed=mixed)


def _w4_page_diagnostic(line, event, mode):
    """Validate the active RO ranges against W4EV in the same snapshot."""
    invalid = {"status": "invalid"}
    if event["status"] == "unavailable" and line == "W4PG unavailable":
        return {"status": "unavailable"}
    if event["status"] != "observed" or len(line) >= 96:
        return invalid
    hit = re.fullmatch(
        r"W4PG ro=([0-9]{1,2}) other=([0-9]{1,2}) min=([0-9]{1,4}) max=([0-9]{1,4}) "
        r"uniq=([0-9]{1,2}) phdr14=([0-9]{1,2}) phdr15=([0-9]{1,2}) other_fw=([0-9]{1,2})", line)
    if not hit:
        return invalid
    ro, other, low, high, uniq, ph14, ph15, earlier = map(int, hit.groups())
    counts = event["counts"]
    representative_ro = (event["owner"] == "wifi" and event["id"] == 0x13
                         and not event["s2"] and not event["read"] and event["region"] == "fw-ro")
    if (mode not in (3, 4, 5) or (mode >= 4 and ph14) or (mode == 5 and ph15)
            or ro + other != sum(counts.values()) or ro > counts["wifi"]
            or ro != ph14 + ph15 + earlier
            or (representative_ro and not ro)
            or (not representative_ro and ro and ro == counts["wifi"])
            or (not event["mixed"] and (uniq > 1 or (ro and other)))):
        return invalid
    if ro:
        if not 0 <= low <= high < 1210:
            return invalid
        # The extrema must be occupied. Intervening pages need not be.
        least = most = 0
        for first, last, n in ((0, 856, earlier), (857, 1186, ph14), (1187, 1209, ph15)):
            width = max(0, min(last, high) - max(first, low) + 1)
            ends = int(first <= low <= last) + int(low != high and first <= high <= last)
            if n < ends or (n and not width):
                return invalid
            least += max(ends, int(n > 0))
            most += min(width, n)
        if not least <= uniq <= most:
            return invalid
    elif low or high or uniq:
        return invalid
    return dict(status="observed", ro=ro, other=other, min=low, max=high, uniq=uniq,
                phdr14=ph14, phdr15=ph15, other_fw=earlier)


def wifi_ipcr(hud):
    """Do not stitch counters from different snapshots or infer networking."""
    for ms, text in reversed(hud):
        rows = text.splitlines()
        at = next((i for i, row in enumerate(rows) if row.startswith("IPCR ")), None)
        events = [i for i, row in enumerate(rows) if row.startswith("W4EV")]
        pages = [i for i, row in enumerate(rows) if row.startswith("W4PG")]
        if at is None and not events and not pages:
            continue
        result = dict(ms=ms, complete=False, channels_observed=False,
                      qmi_ready_observed=False, network_online=None)
        if pages:
            result["page_diagnostic"] = {"status": "invalid"}
        if events or pages:
            # Never inherit an older Ready report or pair across HUD records.
            result["event_diagnostic"] = {"status": "invalid"}
            if (at is None or events != [at + 5] or not rows[at + 4].startswith("W4M ")
                    or (pages and pages != [at + 6])
                    or sum(row.startswith("IPCR ") for row in rows) != 2):
                return result
        a, b, c, d, e = (rows[at:at+5] + [""] * 5)[:5]
        head = re.fullmatch(
            r"IPCR end=(starting|running|channels|ready|quarantine|stopped) "
            r"phase=(\d+) err=(\d+) fault=(\d+) cmd=(\d+)/(\d+) rxp=(\d+)", a)
        tail = re.fullmatch(
            r"IPCR er=(\d+)/(\d+) tx=(\d+)/(\d+) rx=(\d+) msi=([\da-f]{1,8}) "
            r"evt=(\d+)/(\d+) ge=([\da-f]{1,8})", b)
        if not head or not tail:
            return result
        result["end"] = head[1]
        fields = ("phase", "error", "fault", "commands", "cmd_ok", "rx_posts",
                  "er0", "er1", "tx", "tx_done", "rx", "msi_word",
                  "evt_before", "evt_after", "gerror")
        for key, raw in zip(fields, head.groups()[1:]+tail.groups()):
            if len(raw)>10:
                return result
            result[key] = int(raw, 16 if key in ("msi_word", "gerror") else 10)
            if result[key] > 0xffffffff:
                return result
        if c.startswith("W4 ") or result["end"]=="ready":
            q = re.fullmatch(r"W4 step=(\d+) err=(\d+) mem=(\d+) bytes=(\d+) bdf=(\d+) reg=(\d+)", c)
            done = re.fullmatch(r"W4 init=([01]) fw=([01]) resume=(\d+) ready=([01])", d)
            if not q or not done or any(len(t)>12 for t in q.groups()+done.groups()):
                return result
            result["qmi"] = dict(zip(
                ("step","error","segments","bytes","bdf","regdb","init","fw","resume","ready"),
                map(int,q.groups()+done.groups())))
        # #12826 reached IPCR and exchanged packets before its owner
        # quarantined on W4. Keep that milestone separate from final health.
        result["start_completed"] = (result["commands"] == result["cmd_ok"] == 2
                                     and result["rx_posts"] == 1 and result["er0"] >= 2)
        result["bidirectional_ipcr"] = (result["start_completed"] and result["er1"] > 0
                                       and 0 < result["tx_done"] <= result["tx"] and result["rx"] > 0)
        result["complete"] = True
        result["channels_observed"] = (
            result["phase"] in (3,4,5) and result["end"] in ("channels","running","ready")
            and result["commands"] == result["cmd_ok"] == 2 and result["rx_posts"] == 1
            and result["er0"] >= 2 and result["tx_done"] <= result["tx"]
            and not any(result[k] for k in ("error","fault","gerror","evt_before","evt_after"))
        )
        if "qmi" in result:
            v = result["qmi"]
            fits = 0 < v["bytes"] <= 996 * 4096  # original W4 owner
            if e.startswith("W4M "):
                extra = re.fullmatch(
                    r"W4M cap=(\d{1,6}) need=(\d{1,9}) code=([0-4]) "
                    r"a=(\d{1,10})/(\d{1,10}) b=(\d{1,10})/(\d{1,10})", e)
                if not extra:
                    result["complete"] = False
                    return result
                cap, need, code, t0, n0, t1, n1 = map(int,extra.groups())
                if cap != 2605 or max(t0,n0,t1,n1) > 0xffffffff:
                    result["complete"] = False
                    return result
                result["memory"] = dict(capacity_pages=cap, required_pages=need,
                                        status=("ok","invalid","type","capacity","encode")[code],
                                        first_two=[[t0,n0],[t1,n1]][:v["segments"]])
                fits = (code == 0 and 0 < need <= cap and 0 < v["bytes"] <= need * 4096
                        and need * 4096 - v["bytes"] < v["segments"] * 4096)
                if v["segments"] in (1,2):
                    fits = (fits and n0 > 0 and (n1 > 0) == (v["segments"] == 2)
                            and n0+n1 == v["bytes"]
                            and (n0+4095)//4096 + (n1+4095)//4096 == need)
            result["qmi_ready_observed"] = (
                result["channels_observed"] and result["phase"] == 5 and result["end"] == "ready"
                and v["step"] == 18 and v["init"] == v["ready"] == 1 and not v["error"]
                and 1 <= v["segments"] <= 52 and fits
                and v["bdf"] == 10 and v["regdb"] == 4
                and result["er1"] > 0 and result["tx"] == result["tx_done"] >= 23
                and result["rx"] >= 23)
        if events:
            if "memory" not in result:
                result["complete"] = False
            else:
                result["event_diagnostic"] = _w4_event_diagnostic(rows[at + 5], result)
                if pages:
                    # Legacy isolated W4 records have no W3PG prefix. Never
                    # borrow a policy from another sample or a malformed prefix.
                    policy = [i for i, row in enumerate(rows) if row.startswith("W3PG")]
                    mode = 3
                    if policy:
                        w3 = wifi_w3([(ms, text)]) if policy == [at - 1] else None
                        mode = (w3 or {}).get("paging", {}).get("mode")
                    result["page_diagnostic"] = _w4_page_diagnostic(
                        rows[at + 6], result["event_diagnostic"], mode)
                    if result["page_diagnostic"]["status"] == "invalid":
                        result["event_diagnostic"] = {"status": "invalid"}
                if result["event_diagnostic"]["status"] == "invalid":
                    result["complete"] = False
            result["channels_observed"] = result["qmi_ready_observed"] = False
        return result
    return None


def wifi_ath11k(hud):
    """Single-record Tab S8 snapshots. Report radio and traffic separately from Internet access."""
    layout = (
        ("end install step rc ee evt err", r"ATH end=([a-z0-9-]{1,20}) install=(-?[0-9]+) step=([0-9]+) rc=(-?[0-9]+) ee=([0-9a-f]+) evt=([0-9]+) err=([0-9a-f]+)"),
        ("core ctl scan bss frames peak", r"ATH core=([01]) ctl=([01]) scan=([0-9]+) bss=([0-9]+) frames=([0-9]+) peak=([0-9]+)"),
        ("en link open uc io menu_scan out tx", r"ATH en=([01]) link=([01]) open=([0-9]+) uc=([0-9]+) io=([0-9]+) scan=([0-9]+) out=([0-9]+) tx=([0-9]+)"),
    )
    last = None
    bad = samples = 0
    rddm = fault = False
    for ms, body in hud:
        rows = body.splitlines()
        indices = [i for i,row in enumerate(rows) if row.startswith("ATH ")]
        if not indices:
            continue
        last = {"ms": ms, "complete": False}
        if indices != list(range(indices[0], indices[0] + len(layout))):
            bad += 1
            continue
        fields = {}
        for idx, (names, rule) in zip(indices, layout):
            m = re.fullmatch(rule, rows[idx])
            if not m or len(rows[idx]) >= 96:
                break
            for name, value in zip(names.split(), m.groups()):
                fields[name] = (value if name == "end" else
                                int(value, 16 if name in {"ee", "err"} else 10))
        else:
            if all((-2**31 <= v < 2**31 if k in {"install", "rc"} else 0 <= v < 2**32)
                   for k,v in fields.items() if k != "end"):
                samples += 1
                rddm |= fields["ee"] == 3
                fault |= bool(fields["evt"] or fields["err"])
                last.update(fields, complete=True)
                continue
        bad += 1
    if last is not None:
        last.update(samples=samples, malformed=bad, rddm_seen=rddm, smmu_fault_seen=fault)
    return last


def wifi_airportd_denials(console):
    """Count observed client-open failures for this boot only, without process IDs."""
    return len(re.findall(
        rb"(?m)^IOUC GaokunWifiClient failed MACF in process pid [0-9]+, airportd\r?$",
        console))


def wifi_runtime(rows):
    """One runtime MHI snapshot and optional Apple80211 counters. No identity data."""
    indexes = [i for i, row in enumerate(rows) if row.startswith(("W6H", "W6U"))]
    if not indexes:
        return None
    invalid = {"valid": False}
    at = indexes[0]
    if indexes not in ([at], [at, at+1]) or any(len(rows[i]) >= 96 for i in indexes):
        return invalid
    match = re.fullmatch(
        r"W6H mhi=([0-9a-f]{1,8}) ee=([0-9a-f]{1,8}) bar=([01]) burst=([0-9]{1,10}) err=([0-9]{1,2})",
        rows[at])
    if not match:
        return invalid
    mhi, ee = int(match[1], 16), int(match[2], 16)
    bar, extra, err = map(int, match.groups()[2:])
    if extra > 0xffffffff or err > 14 or (bar and 0xffffffff in (mhi, ee)):
        return invalid
    why = None
    if err == 5:
        # MHI_EE_RDDM (Linux include/linux/mhi.h and GaokunMhiBoot.h)
        # can appear with MHISTATUS still reporting M0. Do not infer it from
        # a stale boot-time W3 sample or an unreadable runtime BAR.
        why = ("read-unavailable" if not bar else "rddm" if ee == 3 else "sys-error" if mhi & 4
               else "not-m0" if ((mhi >> 8) & 255) != 2 else "not-amss" if ee != 2 else None)
        if not why:
            return invalid
    out = dict(valid=True, mhi=mhi, ee=ee, bar_readable=bool(bar), extra_polls=extra,
               error=err, mhi_state=(mhi >> 8) & 255 if bar else None, mission_stop=why)
    if len(indexes) == 2:
        match = re.fullmatch(
            r"W6U if=([01]) l=([0-3]) n=([0-9]{1,2}) open=([0-9]{1,5}) uc=([0-9]{1,5}) "
            r"io=([0-9]{1,5}) scan=([0-9]{1,5}) out=([0-9]{1,5}) no=([0-9]{1,5}) last=([0-9]{1,5})",
            rows[at+1])
        if not match or int(match[3]) > 32 or max(map(int, match.groups())) > 65535:
            return invalid
        keys = "attached link cached opens user_calls ioctls scans returned refused last_type"
        out["menu"] = dict(zip(keys.split(), map(int, match.groups())))
    return out


def wifi_w5(hud):
    """Keep network names in the private decode only. Never splice milestones."""
    schema = (
        ("W5A", "state err cr sz max htt ep msg setup"),
        ("W5W", "build rf req ext phy cfg mode"),
        ("W5I", "init ready mac n sta pdev id passive status"),
        ("W5C", "start done reason bss rx tx"),
        ("W5D", "faults txro hdr"),
    )
    last = None
    seen = {}
    for ms, text in hud:
        rows = text.splitlines()
        lines = [i for i, line in enumerate(rows) if line.startswith("W5")]
        if not lines:
            continue
        last = dict(ms=ms, complete=False, scan_observed=False, network_online=None)
        runtime = wifi_runtime(rows)
        if runtime is not None:
            last["runtime"] = runtime
            if not runtime["valid"]:
                continue
        # JOIN belongs to this exact W5 sample. Association and VDEV_UP
        # submission alone do not imply an authorized port or a DHCP lease.
        joins = [i for i,row in enumerate(rows) if row.startswith("JOIN")]
        station = None
        if joins:
            if joins != [lines[-1]+1] or len(rows[joins[0]]) >= 96:
                continue
            match = re.fullmatch(
                r"JOIN p=(\d{1,2}) e=(\d{1,2}) hit=([01]) tx=([0-8]) ack=([0-3]) rsp=([0-3]) "
                r"aid=(\d{1,4}) st=([a-f0-9]{1,8}) lost=(\d{1,5})", rows[joins[0]])
            if not match:
                continue
            names = "phase error matched tx ack responses aid status lost".split()
            station = {k:int(v,16 if k=="status" else 10) for k,v in zip(names,match.groups())}
            if (station["phase"]>13 or station["error"]>9 or station["aid"]>2007
                    or station["lost"]>65535):
                continue
        # W6 snapshots travel with the station result, never combine
        # fields across HUD samples. M1 reception does not imply a key.
        dp_rows = [i for i,row in enumerate(rows) if row.startswith(("HTT ", "W6R "))]
        net_rows = [i for i,row in enumerate(rows) if row.startswith(("W6N", "W6I"))]
        if net_rows and (not dp_rows or net_rows != [dp_rows[-1]+1,dp_rows[-1]+2]):
            continue
        datapath = None
        if dp_rows:
            if not joins or dp_rows != [joins[0]+1,joins[0]+2]:
                continue
            ht = re.fullmatch(
                r"HTT dbs=([01]) tx=(\d{1,2}) rx=(\d{1,10}) ver=(\d{1,3})\.(\d{1,3}) seen=([01]) map=([01])"
                r"(?: m4=([01])/([01])/([01])/([0-7])/(\d{1,2}) k=([0-2])/([0-2])/([01]) f=(10|[0-9]) s=([0-9a-f]{1,8}))?",
                rows[dp_rows[0]])
            rx = re.fullmatch(
                r"W6R u=([0-9]) l=([0-5]) take=(\d{1,7}) rx=(\d{1,7}) eth=(\d{1,7}) m1=(\d{1,3}) other=([01])"
                r"(?: m2=([01])/([01])/([01])/([0-7])/(\d{1,2}) m3=([01])/(\d{1,3}) e=([0-7]))?",
                rows[dp_rows[1]])
            if not ht or not rx or any(len(rows[i])>=96 for i in dp_rows):
                continue
            keys = "dbs htt_tx htt_rx major minor peer_seen mapped umac lmac taken rx ethernet m1 other".split()
            d = dict(zip(keys, map(int, ht.groups()[:7]+rx.groups()[:7])))
            ceiling = 9999999 if net_rows else 127
            if (d["htt_tx"]>6 or d["htt_rx"]>0xffffffff or max(d["major"],d["minor"])>255
                    or d["mapped"]>d["peer_seen"] or d["taken"]>ceiling
                    or not d["m1"]<=d["ethernet"]<=d["rx"]<=ceiling):
                continue
            if rx.group(8) is not None:
                fields = "sent consumed done source reason valid invalid error".split()
                pair = dict(zip(fields, map(int, rx.groups()[7:])))
                if (pair["reason"] > 15 or pair["invalid"] > 127
                        or (not pair["sent"] and any(pair[k] for k in fields[1:7]))
                        or (pair["sent"] and not d["m1"])
                        or (not pair["done"] and (pair["reason"] or
                            (pair["source"] and pair["error"] != 3)))
                        or (pair["done"] and pair["source"] not in (0, 3))):
                    continue
                d["pairwise"] = pair
            if ht.group(8) is not None:
                if "pairwise" not in d:
                    continue
                fields = "sent consumed done source reason issued accepted auth_queued error".split()
                k = dict(zip(fields, map(int, ht.groups()[7:16])))
                k["status"] = int(ht[17], 16)
                if (k["reason"] > 15 or (k["status"] != 0) != (k["error"] == 9)
                        or (not k["sent"] and any(k[name] for name in fields[1:8]))
                        or (k["sent"] and not (pair["valid"] and pair["consumed"] and
                            pair["done"] and not pair["source"] and not pair["reason"]))
                        or (not k["done"] and (k["reason"] or
                            (k["source"] and pair["error"] != 3)))
                        or (k["done"] and k["source"] not in (0, 3))
                        or (k["issued"] and not (k["consumed"] and k["done"]
                            and not k["source"] and not k["reason"]))
                        or not 0 <= k["issued"]-k["accepted"] <= 1
                        or (k["auth_queued"] and (k["accepted"] != 2 or k["error"]))):
                    continue
                d["keys"] = k
            if net_rows:
                if "keys" not in d or any(len(rows[i])>=96 for i in net_rows):
                    continue
                nl = re.fullmatch(
                    r"W6N p=([0-5]) u=(\d{1,3}) tx=(\d{1,10}) c=(\d{1,10}) a=(\d{1,10}) rx=(\d{1,10}) r=(\d{1,10}) e=([0-5])",
                    rows[net_rows[0]])
                ni = re.fullmatch(
                    r"W6I ip=([0-2]) dh=([a-f0-9]) arp=([0-3]) ic=([a-f0-9]) drop=(\d{1,10}) mask=([0-9a-f]{1,2})"
                    r"(?: dns=([0-3]) tcp=([0-7]) web=([0-3]))?",
                    rows[net_rows[1]])
                if not nl or not ni:
                    continue
                net = dict(zip("state unit tx completed ack rx reposted error".split(), map(int, nl.groups())))
                net.update(ip=int(ni[1]), dhcp=int(ni[2],16), arp=int(ni[3]), icmp=int(ni[4],16),
                           dropped=int(ni[5]), drop_mask=int(ni[6],16))
                if ni[7] is not None:
                    net.update(dns=int(ni[7]), tcp=int(ni[8]), web=int(ni[9]))
                if (max(net.values())>0xffffffff or net["unit"]>255 or net["drop_mask"]>127
                        or not net["completed"]<=net["tx"]<=net["completed"]+1
                        or net["ack"]>net["tx"] or net["rx"]>d["ethernet"]
                        or net["reposted"]>d["rx"] or d["taken"]>127+net["reposted"]
                        or (net["ip"] and net["state"]!=4)
                        or (net["ip"]==2 and (net["dhcp"]&12)!=12)
                        or (net["state"]==4 and (not k["auth_queued"] or net["error"]))):
                    continue
                d["port"] = net
            datapath = d
        at = lines[0]
        if (at < 5 or not rows[at-5].startswith("IPCR end=") and
                not (at >= 7 and rows[at-7].startswith("IPCR end=") and rows[at-1].startswith("W4PG "))
                or sum(row.startswith("IPCR ") for row in rows) != 2
                or lines != list(range(at, at+len(lines))) or len(lines) not in (5, 7, 9)
                or any(len(rows[i]) >= 96 for i in lines)):
            continue
        values = {}
        try:
            for row, (tag, keys) in zip(rows[at:], schema):
                name, *pairs = row.split()
                if name != tag or [p.split("=")[0] for p in pairs] != keys.split():
                    raise ValueError
                for pair in pairs:
                    key, raw = pair.split("=")
                    if key == "mac":
                        if not re.fullmatch("[a-f0-9]{12}", raw):
                            raise ValueError
                        values[key] = raw
                    elif key == "ext":
                        if not re.fullmatch("[01]/[01]", raw):
                            raise ValueError
                        values["ext"], values["ext2"] = map(int, raw.split("/"))
                    else:
                        hexval = key in ("phy", "build", "id", "status")
                        if not re.fullmatch("[a-f0-9]{1,8}" if hexval else "[0-9]{1,10}", raw):
                            raise ValueError
                        values[key] = int(raw, 16 if hexval else 10)
                        if values[key] > 0xffffffff:
                            raise ValueError
            v = values
            if v["bss"] > 32 or any(v[k] > 1 for k in ("setup","ready","sta","passive","start","done")):
                raise ValueError
            batch = {}
            for j in range(at+5, at+len(lines), 2):
                b = re.fullmatch(r"W5B i=(\d{1,2}) mac=([0-9a-f]{12}) mhz=(\d{4}) "
                                 r"ch=(\d{1,3}) dbm=(-?\d{1,3}) rsn=([01])", rows[j])
                name = re.fullmatch(r"W5S i=(\d{1,2}) hex=(-|(?:[0-9a-f]{2}){1,32})", rows[j+1])
                if not b or not name or b[1] != name[1]:
                    raise ValueError
                i, mhz, ch, dbm = map(int,(b[1], b[3], b[4], b[5]))
                if (i >= v["bss"] or i in batch or not -128 <= dbm <= 0
                        or (station is None and mhz not in (*range(2412,2463,5),5180,5200,5220,5240))
                        or (station is not None and (mhz,ch)!=(5745,149))):
                    raise ValueError
                band = "2.4" if mhz < 3000 else "5"
                raw = "" if name[2] == "-" else name[2]
                batch[i] = dict(index=i, bssid=b[2], mhz=mhz, band_ghz=band, channel=ch,
                                rssi_dbm=dbm, rsn=b[6]=="1", ssid_hex=raw,
                                ssid=bytes.fromhex(raw).decode("utf-8", "replace"))
        except ValueError:
            continue
        # Each snapshot has all health fields. Only rotate BSS pairs from
        # the same completed scan, never use an earlier Ready to qualify it.
        link = wifi_ipcr([(ms, text)]) or {}
        menu = (runtime or {}).get("menu")
        if menu and (station is None or not net_rows):
            continue
        clean = (link.get("qmi_ready_observed") and link.get("evt_before")==link.get("evt_after")==0
                 and v["cfg"]==v["mode"]==1 and v["state"]==8 and v["status"]==v["err"]==v["reason"]==v["faults"]==v["hdr"]==v["txro"]==0
                 and v["cr"] and v["sz"] and v["msg"] and v["rf"] and v["ext"]
                 and 0 < v["htt"] < min(9,v["max"]) and 0 < v["ep"] < min(9,v["max"])
                 and v["htt"] != v["ep"] and v["setup"]==v["ready"]==v["sta"]==v["passive"]==1
                 and v["init"]==332 and v["n"]==(16 if menu else 1 if station is not None else 15) and v["pdev"]==0 and v["id"]==0xa000
                 and v["start"]==v["done"]==1 and v["tx"]==7 and v["rx"]>0
                 and int(v["mac"],16) and not int(v["mac"][:2],16)&1)
        last.update(complete=True, fields=v, completed_cleanly=bool(clean))
        if station is not None:
            s = station
            s["association_observed"] = bool(
                clean and v["bss"] and s["phase"]==13 and s["error"]==s["status"]==0
                and s["matched"] and s["tx"]==8 and s["ack"]==s["responses"]==3 and s["aid"])
            last["station"] = station
            if datapath is not None:
                d = datapath
                d["m1_observed"] = bool(s["association_observed"] and d["dbs"] and
                    d["htt_tx"]==6 and d["htt_rx"]>=2 and d["major"]==3 and d["peer_seen"]
                    and d["umac"]==9 and d["lmac"]==5 and d["taken"]>=d["rx"]
                    and d["m1"] and not d["other"])
                if "pairwise" in d:
                    pair = d["pairwise"]
                    ok = d["m1_observed"] and not pair["error"]
                    pair["ack_observed"] = bool(ok and pair["done"] and
                                                pair["source"] == pair["reason"] == 0)
                    pair["m3_observed"] = bool(ok and pair["valid"])
                if "keys" in d:
                    k = d["keys"]
                    k["m4_ack_observed"] = bool(pair["m3_observed"] and k["done"] and
                                                k["source"] == k["reason"] == 0)
                    k["both_installed"] = bool(k["m4_ack_observed"] and k["accepted"] == 2
                                               and not k["status"])
                    # PEER_SET_PARAM has no association/lease semantics.
                    k["authorization_submitted"] = bool(k["both_installed"] and k["auth_queued"]
                                                        and not k["error"] and d["mapped"]
                                                        and not s["lost"])
                if "port" in d:
                    net = d["port"]
                    net["link_observed"] = bool(k["authorization_submitted"] and net["state"]==4
                                                and not net["error"])
                    net["dhcp_observed"] = bool(net["link_observed"] and net["ip"]==2 and
                                                net["ack"] and net["rx"])
                    # Local DHCP or IPv4 alone does not establish Internet reachability.
                last["datapath"] = d
        if not clean:
            seen.clear()
            continue
        key = (v["mac"], v["bss"], v["build"])
        peers = seen.setdefault(key,{})
        peers.update(batch)
        last["networks"] = [peers[k] for k in sorted(peers)]
        # Network mode intentionally emits no BSS identities. A validated
        # cache count can attest reception, never the visible menu or Internet.
        last["scan_observed"] = bool(batch or (menu and menu["cached"] and v["bss"]))
        last["all_slots_captured"] = bool(batch) and len(peers)==v["bss"]
    return last


def wifi_w3(hud):
    """Decode only the last W3MHI HUD row; never export raw text or infer a link.

    The row is firmware/MHI evidence only. In particular, EE=AMSS (2) is
    neither association nor a network connection; network_online stays None.
    A truncated or malformed row keeps at most its allowlisted stop label and
    can never be promoted to mission_mode. Older fw-open/no-sbl rows remain
    useful diagnostics without implying that any firmware ran.
    """
    line = None
    following = None
    paging_line = None
    ms = None
    for when, body in reversed(hud):
        rows = body.splitlines()
        index = next((i for i in range(len(rows) - 1, -1, -1)
                      if rows[i].startswith("W3MHI ")), None)
        if index is not None:
            ms, line = when, rows[index].rstrip(" \r")
            if index + 1 < len(rows):
                following = rows[index + 1].rstrip(" \r")
                if re.match(r"W3EV(?:[ \t]|$)", following):
                    if index + 2 < len(rows):
                        candidate = rows[index + 2].rstrip(" \r")
                        if re.match(r"W3PG(?:[ \t]|$)", candidate):
                            paging_line = candidate
                elif re.match(r"W3PG(?:[ \t]|$)", following):
                    paging_line = following
            break
    if line is None:
        return None
    report = {
        "ms": ms, "end": None, "complete": False, "mission_mode": False,
        "amss_observed": False, "network_online": None,
        "event_diagnostic": None, "fields": {},
    }

    def done():
        if following is not None and re.match(r"W3EV(?:[ \t]|$)", following):
            report["event_diagnostic"] = _w3_event_diagnostic(following, report)
        if paging_line is not None:
            report["paging"] = _w3_paging_diagnostic(paging_line, report)
        return report

    match = re.fullmatch(r"W3MHI end=([a-z0-9][a-z0-9-]{0,63})(?: (.*))?", line)
    if not match or not _w3_known_end(match[1]):
        return done()
    end, rest = match[1], match[2] or ""
    report["end"] = end
    fields = {}
    parsed = False
    # Transitional FAT-loader builds (#12194) added s=N before legacy EE traces.
    legacy_source = re.match(r"s=([0-3]) (?=ee=)", rest)
    if legacy_source:
        rest = rest[legacy_source.end():]

    def numbers(groups, kinds):
        values = {}
        for (key, raw), kind in zip(groups, kinds):
            value = _w3_u(raw, *kind)
            if value is None:
                return None
            values[key] = value
        return values

    if end in _W3_BARE_ENDS:
        parsed = not rest
    elif end in _W3_TERMINAL_ENDS:
        # Current MhiBoot final row. The legacy final row also uses end=ok
        # and rddm, but has a different, arrow-separated EE layout.
        hit = re.fullmatch(
            r"s=(\d{1,10}) p=(\d{1,10})/(\d{1,10}) ee=(\d{1,10}) "
            r"mhi=([0-9a-fA-F]{1,8}) bhi=([0-9a-fA-F]{1,8}) "
            r"e=([0-9a-fA-F]{1,8}) err=([0-9a-fA-F]{1,8}) "
            r"evt=(\d{1,10})->(\d{1,10})", rest,
        )
        if hit:
            values = numbers(
                zip(("fw_src", "failed_phase", "error", "ee", "mhi", "bhi",
                     "error_code", "smmu_error", "evt_before", "evt_after"),
                    hit.groups()),
                ((32,), (32,), (32,), (32,), (32, 16), (32, 16), (32, 16),
                 (32, 16), (32,), (32,)),
            )
            if values is not None:
                fields, parsed = values, True
        if not parsed and end in ("ok", "rddm", "bhie-fail", "amss-timeout"):
            hit = re.fullmatch(
                r"ee=([0-9a-fA-F]{1,8})->([0-9a-fA-F]{1,8})->([0-9a-fA-F]{1,8}) "
                r"bhi=([0-9a-fA-F]{1,8}) bhie=([0-9a-fA-F]{1,8}) "
                r"mhi=([0-9a-fA-F]{1,8}) err=([0-9a-fA-F]{1,8}) "
                r"evt=(\d{1,10})->(\d{1,10})", rest,
            )
            if hit:
                values = numbers(
                    zip(("ee_start", "ee_sbl", "ee", "bhi", "bhie", "mhi",
                         "smmu_error", "evt_before", "evt_after"), hit.groups()),
                    ((32, 16), (32, 16), (32, 16), (32, 16), (32, 16),
                     (32, 16), (32, 16), (32,), (32,)),
                )
                if values is not None:
                    values["ee_trace"] = [
                        values.pop("ee_start"), values.pop("ee_sbl"), values["ee"]
                    ]
                    fields, parsed = values, True
    elif end in ("already-amss", "no-sbl"):
        hit = re.fullmatch(
            r"ee=([0-9a-fA-F]{1,8})->([0-9a-fA-F]{1,8})->([0-9a-fA-F]{1,8}) "
            r"bhi=([0-9a-fA-F]{1,8}) mhi=([0-9a-fA-F]{1,8}) "
            r"err=([0-9a-fA-F]{1,8}) evt=(\d{1,10})->(\d{1,10})", rest,
        )
        if hit:
            values = numbers(
                zip(("ee_start", "ee_sbl", "ee", "bhi", "mhi", "smmu_error",
                     "evt_before", "evt_after"), hit.groups()),
                ((32, 16), (32, 16), (32, 16), (32, 16), (32, 16),
                 (32, 16), (32,), (32,)),
            )
            if values is not None:
                values["ee_trace"] = [
                    values.pop("ee_start"), values.pop("ee_sbl"), values["ee"]
                ]
                fields, parsed = values, True
    elif end.startswith("probe-"):
        hit = re.fullmatch(
            r"err=([0-9a-fA-F]{1,8}) evt=(\d{1,10})->(\d{1,10})", rest,
        )
        if hit:
            values = numbers(
                zip(("smmu_error", "evt_before", "evt_after"), hit.groups()),
                ((32, 16), (32,), (32,)),
            )
            status = _w3_u(end.removeprefix("probe-"), 32)
            if values is not None and status is not None:
                fields, parsed = {"probe_status": status, **values}, True
    elif end.startswith("bhi-"):
        hit = re.fullmatch(
            r"ee=([0-9a-fA-F]{1,8})->([0-9a-fA-F]{1,8}) "
            r"bhi=([0-9a-fA-F]{1,8}) mhi=([0-9a-fA-F]{1,8}) "
            r"err=([0-9a-fA-F]{1,8}) evt=(\d{1,10})->(\d{1,10})", rest,
        )
        if hit:
            values = numbers(
                zip(("ee_start", "ee", "bhi", "mhi", "smmu_error", "evt_before",
                     "evt_after"), hit.groups()),
                ((32, 16), (32, 16), (32, 16), (32, 16), (32, 16), (32,), (32,)),
            )
            result = _w3_u(end.removeprefix("bhi-"), 32)
            if values is not None and result is not None:
                values["ee_trace"] = [values.pop("ee_start"), values["ee"]]
                fields, parsed = {"bhi_result": result, **values}, True
    elif end == "layout":
        hit = re.fullmatch(
            r"s=(\d{1,10}) bhi=([0-9a-fA-F]{1,8}) bhie=([0-9a-fA-F]{1,8})", rest,
        )
        if hit:
            values = numbers(
                zip(("fw_src", "bhi", "bhie"), hit.groups()),
                ((32,), (32, 16), (32, 16)),
            )
            if values is not None:
                fields, parsed = values, True
    elif end.startswith("fw-"):
        if end == "fw-open":
            hit = re.fullmatch(r"rc=(-?\d{1,11})", rest)
            if hit:
                values = numbers((("rc", hit[1]),), ((32, 10, True),))
                if values is not None:
                    fields, parsed = values, True
        if not parsed and end == "fw-size":
            hit = re.fullmatch(r"rc=(-?\d{1,11}) sz=(\d{1,20})", rest)
            if hit:
                values = numbers(zip(("rc", "sz"), hit.groups()),
                                 ((32, 10, True), (64, 10, False)))
                if values is not None:
                    fields, parsed = values, True
        if not parsed and end == "fw-pages":
            hit = re.fullmatch(r"n=(\d{1,10})", rest)
            if hit:
                values = numbers((("n", hit[1]),), ((32,),))
                if values is not None:
                    fields, parsed = values, True
        if not parsed and end == "fw-read":
            hit = re.fullmatch(r"rc=(-?\d{1,11}) res=(-?\d{1,11})", rest)
            if hit:
                values = numbers(zip(("rc", "res"), hit.groups()),
                                 ((32, 10, True), (32, 10, True)))
                if values is not None:
                    fields, parsed = values, True
        if not parsed:
            hit = re.fullmatch(r"src=(\d{1,10}) rc=(-?\d{1,11})", rest)
            if hit:
                values = numbers(zip(("fw_src", "rc"), hit.groups()),
                                 ((32, 10, False), (32, 10, True)))
                if values is not None:
                    fields, parsed = values, True
    elif end.startswith("smmu-"):
        if not rest:
            parsed = True
        else:
            hit = re.fullmatch(
                r"p=([0-9a-fA-F]{1,8})->([0-9a-fA-F]{1,8}) "
                r"c=([0-9a-fA-F]{1,8}) err=([0-9a-fA-F]{1,8}) unc=([01])", rest,
            )
            if hit:
                values = numbers(
                    zip(("prod_before", "prod_after", "cons_after", "errors",
                         "uncertain"), hit.groups()),
                    ((32, 16), (32, 16), (32, 16), (32, 16), (1,)),
                )
                if values is not None:
                    values["uncertain"] = bool(values["uncertain"])
                    fields, parsed = values, True

    if not parsed or fields.get("fw_src", 0) > 3:
        return done()
    if legacy_source:
        fields["fw_src"] = int(legacy_source[1])
    report["complete"] = True
    report["fields"] = fields
    if end == "ok":
        if "ee_trace" in fields:
            report["mission_mode"] = (
                fields["ee"] in (2, 4) and fields["smmu_error"] == 0
            )
        else:
            report["mission_mode"] = (
                fields["ee"] in (2, 4) and fields["failed_phase"] == 0
                and fields["error"] == 0 and fields["error_code"] == 0
                and fields["smmu_error"] == 0
            )
        if "failed_phase" in fields:
            # MHI_STATUS state is bits 15:8 (M0=2), SYSERR is bit 2;
            # BHI_STATUS state is bits 31:30 (success=2). AMSS observation
            # tolerates a nonzero error_code but requires a clean phase.
            report["amss_observed"] = (
                fields["failed_phase"] == 0 and fields["error"] == 0
                and fields["ee"] == 2
                and ((fields["mhi"] >> 8) & 0xFF) == 2
                and not (fields["mhi"] & 0x4)
                and (fields["bhi"] >> 30) == 2
            )
    return done()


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


FLEX_FIELDS = ("A2F.m21", "A2F.err", "A2F.wide", "A2F.used",
               "A2R.lease", "A2R.size", "A2R.both", "A2R.other", "A2B.partial")
WC_FIELDS = ("A2W.pub", "A2W.acq", "A2W.attr", "A2W.held", "A2W.deny")
IDLE_FIELDS = ("A2O.pub", "A2O.acq", "A2O.ref", "A2O.busy", "A2O.unknown")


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
    flex = {}
    if any("A2F.m21" in s for s in rows):
        # Boot totals are not activity deltas. Keep missing data as None,
        # including either end of a truncated or reset counter interval.
        flex["flex_last"] = {k: rows[-1].get(k) for k in FLEX_FIELDS}
        flex["flex_active"] = {k: total(k) for k in FLEX_FIELDS}
    if any("A2W.pub" in s for s in rows):
        flex["wc_last"] = {k: rows[-1].get(k) for k in WC_FIELDS}
        flex["wc_active"] = {k: total(k) for k in WC_FIELDS}
    if any("A2O.on" in s for s in rows):
        flex["idle_last"] = {k: rows[-1].get(k) for k in ("A2O.on", *IDLE_FIELDS)}
        flex["idle_active"] = {k: total(k) for k in IDLE_FIELDS}
        # Idle omissions are already part of skipKiB/savedKiB. Do not subtract twice.
        for name, gross, omit in (("publish", pub, skipped), ("acquire", acq, saved)):
            flex["active_"+name+"_maintained_kib"] = (
                gross - omit if gross is not None and omit is not None and gross >= omit else None
            )
    return {
        "state": state, "last": last, **flex,
        "active_intervals": len(windows),
        "active_publish_potential_pct": percent(expected, pub),
        "active_publish_omitted_pct": percent(skipped, pub),
        "active_retire_omitted_pct": percent(saved, acq),
        "active_omitted_mib_per_copy": (
            round((skipped + saved) / (1024 * copies), 3)
            if copies and skipped is not None and saved is not None else None
        ),
    }


def ubwc_trial_row(row):
    """DUBT. #90245 lacks w/l/r/x, #90948 lacks the two BLEND_CFG masks."""
    if len(row) >= 96:
        return None
    m = re.fullmatch(
        r"DUBT rc=(\d{1,3}) on=([01]) fc=([0-4])/([0-4]) ue=([0-9a-f]{1,8})/([0-9a-f]{1,8}) rs=([01]) pin=([01])"
        r"(?: q=([0-4])([0-4]))?(?: w=([0-9a-f]{1,2}) l=([0-9a-f]{1,7}) r=([0-9a-f]{1,7}) x=([0-9a-f]{1,8}))?", row)
    if not m:
        return None
    result = dict(rc=int(m[1]), on=int(m[2]), fc=[int(m[3]), int(m[4])],
                  ue=[int(m[5], 16), int(m[6], 16)], rs=int(m[7]), pin=int(m[8]))
    if m[9] is not None:
        result["q"] = [int(m[9]), int(m[10])]
        if result["rc"] == 0 and result["q"] not in ([0, 0], [3, 3]):
            return None
    if m[11] is not None:
        w, left, right, xor = (int(v, 16) for v in m.groups()[10:])
        if result["rc"] not in (11, 12, 15) or (left | right) >= 1 << 25:
            return None
        first = left or right
        if (not first or (first & -first) in (1 << 4, 1 << 5, 1 << 24)) and xor:
            return None
        if result["rc"] == 15 and (not first or not w & 64):
            return None
        if result["rc"] == 11 and (first or w & 64):
            return None
        result.update(w=w, l=left, r=right, x=xor)
    elif result["rc"] == 15:
        return None
    return result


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
            if group == "DUBT":
                if match := re.fullmatch(r"DUBT pending=([012])", row):
                    values["DUBT.pending"] = int(match[1])
                elif trial := ubwc_trial_row(row):
                    values.update({f"DUBT.{k}": v for k, v in trial.items()})
                continue
            if group == "DPU4":
                # One physical scan interval, independent of GOP copies and input.
                # Old DPU1 mode guesses and DPU3 latch checks cannot supply this.
                match = re.fullmatch(
                    r"DPU4 n=(\d+) us=(\d+) a=(\d+) b=(\d+|na)"
                    r"(?: en=([0-3]) st=([13]) eq=([01]|na) fl=([0-3]))?", row)
                if match:
                    index, us, a = map(int, match.groups()[:3])
                    b = None if match[4] == "na" else int(match[4])
                    detail = {}
                    if match[5] is not None:
                        # DPU8 STATUS[0] is live. TIMING_ENGINE_EN need not
                        # agree, e.g. both counters may run from one master.
                        dual = match[6] == "3"
                        if (dual != (b is not None) or dual != (match[7] != "na")
                                or (match[7] == "1" and a != b)):
                            continue
                        detail = dict(enable_mask=int(match[5]), active_mask=int(match[6]),
                                      counters_equal=match[7] == "1" if dual else None,
                                      endpoint_vig_pending=int(match[8]))
                    # Exclude backwards deltas. A disabled INTF2 is distinct from a stall.
                    if (2 <= index <= 4 and 0 < us <= 0xffffffff and
                            a < 1 << 31 and (b is None or b < 1 << 31)):
                        values["DPU4"] = {
                            "sample": index, "elapsed_us": us,
                            "intf1_frames": a, "intf2_frames": b,
                            "intf1_hz": round(a * 1e6 / us, 3),
                            "intf2_hz": None if b is None else round(b * 1e6 / us, 3),
                            **detail,
                        }
                continue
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
                "NML",
                "NMP", "D565", "DFQ", "WSQ", "WCA", "DRATE", "DTS", "DSIP", "DFET", "DTR",
                "UBP", "DUBR", "DUBWC", "DVIG", "DCARV", "DSW", "DE2",
                "A1",
                "A2",
                "A2B", "A2F", "A2R", "A2W", "A2O",
                "COH",
                "COHR", "COHA", "COHP", "COHS", "COHT", "CIMP", "CSRC", "CPRF",
                "PF",
                "DCVS",
                "PMAP",
            }:
                continue
            for field, value in re.findall(r"(\w+)=(-?[0-9a-fA-F]+(?:/\d+)?)", row):
                if ((group == "DSIP" and field in ("ctl0","ctl1","cmd0","cmd1"))
                    or (group == "DUBWC" and field in ("dec","st","c2","pred"))
                    or (group == "DVIG" and field in ("q0","q1","e0","e1","vs","fc"))):
                    data = int(value, 16)
                elif group == "BO" and field == "failure":
                    data = int(value, 16)
                elif group in ("COVER", "OSK", "A1", "COH", "UBP", "DUBR") and field == "rc":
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
            if "A2F.m21" in prev or "A2F.m21" in cur:
                for key in FLEX_FIELDS:
                    record[key] = delta(key)
            if "A2W.pub" in prev or "A2W.pub" in cur:
                for key in WC_FIELDS:
                    record[key] = delta(key)
            if "A2O.on" in prev or "A2O.on" in cur:
                for key in IDLE_FIELDS:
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
                "PROBE.inFlight",
                "GPU.panelIRQ",
                "GPU.panelWake",
                "GPU.panelTimer",
                "GPU.panelOpen",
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
    # desktop-metal.patch: bit 1 = plugin, bit 2 = freedreno. A standalone
    # bundle has no Turnip mark. Require independent WS userspace submissions
    # and native rotations to advance together; images=2 also occurs on crashes.
    # The runtime CDHash is checked separately, never inferred from the mask.
    plugin_only = bool(active) and all(
        r.get("GPU.images") == 2 and r.get("GPU.mark") == 0 for r in active
    )
    consecutive = best = 0
    advancing = []
    previous = None
    for r in samples:
        valid = (
            r.get("GPU.WS", 0) > 0
            and r["GPU.WS"] == r.get("session_pid")
            and (plugin_only or (r.get("GPU.images") == 6 and r.get("GPU.mark") == 0x6803))
            and r.get("GPU.opens", 0) > 0
            and r.get("GPU.selectors", 0) > 0
            and r.get("GPU.submitted", 0) >= r.get("GPU.completed", 0) > 2
            and isinstance(r.get("GPU.submit"), list)
            and len(r["GPU.submit"]) == 2
            and r["GPU.submit"][0] > r["GPU.submit"][1]
            and (not plugin_only or (r["GPU.submit"][1] == 0 and r.get("NML.ok", 0) > 0
                                     and r.get("NML.stop") == 0))
            and all(k in r and not fault(r, k) for k in fields)
            and r.get("GOP.rejected") == 0
        )
        if (
            previous
            and valid
            and 0 < r["ms"] - previous["ms"] <= 6000
            and previous["GPU.WS"] == r["GPU.WS"]
            and r["GPU.submit"][0] > previous["GPU.submit"][0]
            and (not plugin_only or r["NML.ok"] > previous["NML.ok"])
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
        "plugin_only_samples": plugin_only,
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


def dpu_route(hud):
    """One repeated GR0/GR1 snapshot, never a grant to map or write."""
    lines = {x for _, body in hud for x in body.splitlines() if x.startswith("DPU5 ")}
    if not lines:
        return None
    if len(lines) != 1:
        return {"state": "inconsistent"}
    row = re.fullmatch(
        r"DPU5 end=(map|layout|fault|smr|route|attr|drift|nested|panel|partial|ambiguous|blocked|stable)"
        r" hit=([0-9a-f]) dup=([0-9a-f]) tr=([0-9a-f]) bp=([0-9a-f]) ft=([0-9a-f])"
        r" s1=([0-9a-f]) s2=([0-9a-f]) share=([0-9a-f]) banks=([0-4])", lines.pop())
    if not row:
        return {"state": "malformed"}
    state = row[1]
    hit, dup, trans, bypass, fault, s1, s2, shared, banks = (int(x, 16) for x in row.groups()[1:])
    if state not in ("partial", "ambiguous", "blocked", "stable"):
        return {"state": state if not any(int(x, 16) for x in row.groups()[1:]) else "malformed"}
    expected = "ambiguous" if dup else "partial" if hit != 15 else "blocked" if fault else "stable"
    if (state != expected or (trans | bypass | fault) != hit or (dup | shared) & ~hit
            or (s1 | s2) != trans or (trans & bypass | bypass & fault) & ~dup
            or bool(trans) != bool(banks) or (not dup and banks > trans.bit_count())):
        return {"state": "inconsistent"}
    return dict(state=state, matched=hit, ambiguous=dup, translated_route=trans,
                bypass_route=bypass, fault_route=fault, stage1_route=s1, stage2_route=s2,
                shared=shared, direct_banks=banks, mapping_verified=False)


def dpu_bank(hud):
    """Parse read-only DPU5B single context-bank inspection (never logs raw TTBR/PA)."""
    lines = {x for _, body in hud for x in body.splitlines() if x.startswith("DPU5B ")}
    if not lines:
        return None
    if len(lines) != 1:
        return {"state": "inconsistent"}
    row = re.fullmatch(
        r"DPU5B end=(skip|type|drift|cb1map|cb1raz|s2bad|cb2map|cb2raz|ready)"
        r" cb=(\d+) s2=(\d+) va=([01])/([01]) s1m=([01]) st=([01])"
        r" tcr=([0-9a-f]+)/([0-9a-f]+) fsr=([0-9a-f]+) tt0=([01]) s2m=([01])/([0-9a-f]+)",
        lines.pop(),
    )
    if not row:
        return {"state": "malformed"}
    return {
        "state": row[1],
        "cb": int(row[2]),
        "stage2_cb": int(row[3]),
        "va64": bool(int(row[4])),
        "stage2_va64": bool(int(row[5])),
        "stage1_enabled": bool(int(row[6])),
        "stage1_stall": bool(int(row[7])),
        "stage1_tcr": row[8],
        "stage1_tcr2": row[9],
        "stage1_fsr": row[10],
        "stage1_ttbr0_nonzero": bool(int(row[11])),
        "stage2_enabled": bool(int(row[12])),
        "stage2_fsr": row[13],
    }


def dpu_survey(hud, intervals):
    """Describe one frozen boot survey separately from subsequent live counters."""
    # GaokunSession repeats its one-time register snapshot. Identical repeats
    # aren't additional observations. Never combine halves from different ticks.
    rows = {tuple(row for row in body.splitlines()
                  if row.startswith(("DPU0 ", "DPU1 ", "DPU2 ", "DPU3 ", "DPU2B ")))
            for _, body in hud if "DPU2B " in body}
    if not rows:
        return None
    if len(rows) != 1:
        return {"state": "inconsistent"}
    frozen = rows.pop()
    if len(frozen) != 5:
        return {"state": "incomplete"}
    ctl, timing, pipe, dsi, pair = frozen
    split = re.fullmatch(
        r"DPU2B p2=1 a=([0-9a-f]{1,8})/([0-9a-f]{1,8}) x=(\d+)/(\d+) "
        r"upk=([0-9a-f]{1,8}) fl=([0-9a-f]{1,8}) i2=(?P<fc2>\d+) sp=(?P<valid>[01])", pair)
    primary = re.fullmatch(
        r"DPU2 p=2/0 addr=([0-9a-f]{1,8}) sz=800x2560 str=6400 fmt=237ff op=80000000", pipe)
    intf = re.fullmatch(r"DPU1 i1=1/[01] ht=\d+ vt=(\d+) hz=\d+ dsc=1 w=[01] fc=(\d+) lc=\d+ i2=([01])", timing)
    links = re.fullmatch(r"DPU3 end=probe w=0 vt=0 i2=\d+ d0=(\d+) d1=(\d+) fc=0\+0 rb=0/0", dsi)
    if not (ctl == "DPU0 end=ready hw=80000000 ctl=0 intf=6 dsc=3 fetch=30000"
            and split and primary and intf and links):
        return {"state": "unconfirmed"}
    left, right = (int(split[i], 16) for i in (1, 2))
    x, y = int(split[3]), int(split[4])
    start = left + 4 * x
    # Geometric agreement does not prove mapping ownership or retirement.
    contiguous = (split["valid"] == "1" and left == int(primary[1], 16) and left and right
                  and not (left | right) & 3 and max(x, y) <= 800
                  and 0 < int(split[5], 16) < 0xffffffff
                  and start + 4001 * 4096 <= 1 << 32 and right + 4 * y == start + 3200)
    programmed = intf[3] == "1"
    # Older kernels skipped FC2 based on TIMING_ENGINE_EN alone. Do not
    # turn 'na' into a conclusion about STATUS or the second refresh rate.
    masks = {(v.get("enable_mask"), v.get("active_mask")) for v in intervals}
    status = intervals[0].get("active_mask") if len(masks) == 1 else None
    dual = programmed if status is None else status == 3
    complete = ([v["sample"] for v in intervals] == [2, 3, 4] and len(masks) == 1
                and all((v["intf2_frames"] is not None) == dual for v in intervals))
    result = dict(state="probe", contiguous=bool(contiguous), x_crop=[x, y],
                  base_delta_bytes=right-left, unpack=split[5], vig_flush=int(split[6], 16) & 3,
                  intf2_timing_enable=programmed, intf2_status_active=None if status is None else dual,
                  initial_frame_counts=[int(intf[2]), int(split["fc2"])], intf1_vtotal=int(intf[1]),
                  dsi_vtotal=[int(links[1]), int(links[2])], complete_intervals=complete)
    if complete:
        elapsed = sum(v["elapsed_us"] for v in intervals)
        if status is not None:
            result["vig_clear_at_endpoints"] = all(not v["endpoint_vig_pending"] for v in intervals)
            if dual:
                result["equal_at_endpoints"] = all(v["counters_equal"] for v in intervals)
        for name in ("intf1", "intf2") if dual else ("intf1",):
            result[name + "_hz"] = round(sum(v[name + "_frames"] for v in intervals) * 1e6 / elapsed, 3)
    return result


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
        "active_pending_queries_per_copy": per_copy("PROBE.inFlight"),
        "active_completion_irqs_per_copy": per_copy("GPU.panelIRQ"),
        "active_display_wakes_per_copy": per_copy("GPU.panelWake"),
        "active_display_timers_per_copy": per_copy("GPU.panelTimer"),
        "active_dispatch_wakes_per_copy": per_copy("GPU.panelOpen"),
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
        "dpu_scan_intervals": [v["DPU4"] for v in perf["samples"] if "DPU4" in v],
        "panel_armed": last.get("GPU.panelArms"),
        "panel_dispatch_armed": last.get("GPU.panelGate"),
        "panel_dispatch_signals": last.get("GPU.panelOpen"),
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


def smp_evidence(console):
    """A successful PSCI call does not count as an online processor."""
    regs = [(int(i), int(m, 16)) for i, m in re.findall(
        rb"GK3SMP: cpu=(\d+) mpidr=([0-9a-fA-F]+) register\b", console)]
    online = [int(i) for i in re.findall(rb"GK3SMP: cpu=(\d+) online step=7 psci=0\b", console)]
    counts = re.findall(rb"GK3SMP: scheduler ready, secondary init count=(\d+)\b", console)
    count = int(counts[0]) if len(counts) == 1 else None
    legacy = [int(m, 16) for m in PROFILE["macos"]["mpidrs"]][1:]
    eighth = count == len(legacy) + 1
    expected = ([0x100] if eighth else []) + legacy
    seen = (count == len(expected) and online == list(range(1, len(expected) + 1))
            and (regs == list(enumerate(expected, 1)) or (not regs and not eighth)))
    data = dict(smp_online=online, smp_affinities=[hex(m) for _, m in regs],
                secondary_init_count=count, all_secondaries_observed=seen)
    lines = re.findall(
        rb"GK3C8: mode=([12]) mpidr=100 pre=(-?\d+) issued=([01]) rc=(-?\d+) "
        rb"ack=([01]) post=(-?\d+) admit=([01]) why=([a-z-]+)\b", console)
    if len(lines) == 1:
        mode, pre, issued, rc, ack, post, admit = map(int, lines[0][:-1])
        # #87915 only logged the final affinity after PARK. Never infer the
        # state at the ACK deadline from that value, or count a late reply.
        detail = {}
        markers = console.count(b"GK3C8: waitAff=")
        waits = re.findall(
            rb"GK3C8: waitAff=(-?\d+) ticks=(\d+) seen=([01]) ctx0=(-1|[01]) park=([01])\b",
            console)
        consistent = not markers
        if markers == len(waits) == 1 and issued and rc == 0:
            state, ticks, entered, zero, parked = map(int, waits[0])
            consistent = ((entered and zero != -1 or not entered and zero == -1)
                          and (not parked or (entered and not admit))
                          and (not ack or entered) and (not admit or state == post == 0))
            detail = dict(affinity_at_wait=state, wait_ticks=ticks, entry_seen=bool(entered),
                          x0_zero=None if zero < 0 else bool(zero), park_seen=bool(parked),
                          late_ack=bool(entered and not ack))
        # A vector marker describes the requested path, not proof that
        # the secondary executed it. Do not infer arrival from startAff.
        vectors = console.count(b"GK3C8: vector=")
        starts = re.findall(rb"GK3C8: vector=1 startAff=(-?\d+)\b", console)
        if vectors:
            valid = vectors == len(starts) == markers == 1
            if valid:
                start = int(starts[0])
                detail.update(standard_vector_requested=True, affinity_at_return=start)
                valid = not admit or start in (0, 1, 2)
            consistent = consistent and valid
        if markers or vectors:
            detail["trace_consistent"] = bool(consistent)
        observed = (mode == 2 and pre == 1 and issued and rc == 0 and ack and post == 0 and admit
                    and lines[0][-1] == b"ready" and seen and eighth and consistent
                    and b"GK3C8: release=0 logical=1" in console
                    and b"GK3C8: online=1 logical=1 mpidr=100 total=8" in console)
        data["cpu8"] = dict(mode=mode, affinity_before=pre, issued=bool(issued),
                            cpu_on_rc=rc if issued else None, ack=bool(ack), affinity_after=post,
                            admitted=bool(admit), reason=lines[0][-1].decode(),
                            online_verified=bool(observed),
                            epss_enabled=bool(observed and b"GK3C8: epss=1 lanes=" in console),
                            **detail)
    if eighth:
        data["all_secondaries_observed"] = data.get("cpu8", {}).get("online_verified", False)
    return data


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
    if ath := wifi_ath11k(hud):
        ath["airportd_macf_denials_observed"] = wifi_airportd_denials(console)
        summary["wifi_ath11k"] = ath
    if wifi := wifi_w3(hud):
        wifi["journal_complete"] = (
            summary["missing_records"] == 0 and summary["start"] is not None
        )
        paging_clean = "paging" not in wifi or (
            wifi["paging"].get("status") == "observed"
            and wifi["paging"].get("writes") == 0
            and wifi["paging"].get("hits") == 0
            and wifi["fields"].get("evt_before") == 0
            and wifi["fields"].get("evt_after") == 0
        )
        wifi["firmware_boot_verified"] = (
            wifi["mission_mode"] and wifi["journal_complete"] and not critical
            and release == "D39" and wifi["amss_observed"]
            and wifi["fields"]["evt_before"] <= 64
            and wifi["fields"]["evt_before"] == wifi["fields"]["evt_after"]
            and wifi["event_diagnostic"] is None
            and paging_clean
        )
        summary["wifi_w3"] = wifi
    if link := wifi_ipcr(hud):
        # W3's legacy diagnostic error_code can remain nonzero in M0.
        # Preserve its separate verdict and require matching W3+tail evidence.
        same = wifi and wifi["ms"]==link["ms"] and wifi["journal_complete"]
        pg = wifi.get("paging",{}) if same else {}
        link["clean_run"] = bool(same and not critical and release=="D39"
            and wifi["amss_observed"] and not wifi["fields"]["smmu_error"]
            and wifi["fields"]["evt_before"] == wifi["fields"]["evt_after"] == 0
            and (pg.get("mode"), pg.get("rw")) in ((3, 8), (4, 338), (5, 361)) and pg.get("writes")==0
            and link["channels_observed"])
        summary["wifi_ipcr"] = link
    if scan := wifi_w5(hud):
        scan["verified"] = bool(scan["scan_observed"] and link and link["clean_run"]
                                and link["ms"] == scan["ms"] and pg.get("mode") in (4, 5))
        if "menu" in (scan.get("runtime") or {}):
            scan["airportd_macf_denials_observed"] = wifi_airportd_denials(console)
        summary["wifi_w5"] = scan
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
        if survey := dpu_survey(hud, summary["presentation"]["dpu_scan_intervals"]):
            summary["dpu_survey"] = survey
        if route := dpu_route(hud):
            summary["dpu_route"] = route
        if bank := dpu_bank(hud):
            summary["dpu_bank"] = bank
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
        summary.update(smp_evidence(console))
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
            "transport": {1: "I2C", 2: "GPIO-SPI", 3: "GENI-SPI"}.get(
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
    from paths import optional_d30_backup, runtime_dir
    if a.file:
        file = a.file
    else:
        d30_dir = optional_d30_backup()
        if d30_dir is None:
            raise SystemExit("pass a GK3LOG.BIN file path")
        file = d30_dir / "GK3LOG.BIN"
    try:
        summary, console, hud, critical = decode(file, a.after, a.d31, a.boot)
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc
    if a.kernel_sha256 and summary.get("panic_reports"):
        try:
            resolve_frames(summary["panic_reports"], a.kernel_sha256)
        except (OSError, ValueError, subprocess.CalledProcessError) as exc:
            print("Symbol lookup unavailable", exc)
    out = runtime_dir("journal") / f"{summary['boot']}-{summary['sha256'][:12]}"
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
        if "wifi_ath11k" in summary:
            print("Wi-Fi ath11k", summary["wifi_ath11k"])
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
    if "wifi_w5" in summary:
        scan = summary["wifi_w5"]
        print("W5a passive scan", scan["verified"], "BSS", scan.get("fields", {}).get("bss"))
        if rt := scan.get("runtime"):
            print("W6 runtime", rt, "airportd MACF denials observed", scan.get("airportd_macf_denials_observed"))
    if "wifi_ipcr" in summary:
        print("IPCR and WLFW handshake", summary["wifi_ipcr"])
    if "wifi_w3" in summary:
        print("Wi-Fi W3 MHI firmware evidence (not network connectivity)", summary["wifi_w3"])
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
