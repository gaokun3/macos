"""Build only the pinned Galaxy Tab S8 ath11k core for Gaokun3. No kext or device writes.

Upstream: Jakjjeong/UniXNU-gts8wifi, scripts/build-gts8-wifi.py and drivers/Ath11kWifi
(BSD-2-Clause-Patent). Linux and the other upstream components retain their licenses.
All exported sources, dependency checkouts and artifacts stay in the ignored build tree.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess as sp
import sys
from tempfile import TemporaryDirectory

if __package__:
    from .upstream import GTS, GTS_REV, ROOT, export
else:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from upstream import GTS, GTS_REV, ROOT, export

OUT = ROOT / ".build/wifi"
MODULE = OUT / "Ath12kWifi"
MODULE_REV = "61c3fac122ccfdc54c4adc70eae93c545918928c"
RECIPE_HASH = "ae0eea910e60a9d0feddf1b8c78fc090021592b2b9063182b9f2ba9ca620bbb0"
TARGET = "arm64e-apple-ios27.0"
DP_SHA256 = "41b50c28b124cb69ade3b402c5122fa175d3f0fbb8a7f7c615d61e3e6448508a"


def require(ok, reason):
    if not ok:
        raise SystemExit(reason)


def adapt_control(src):
    """Harden pinned Ath12kWifi@61c3fac src/nw_cfg80211_control.c against post-standby
    and multi-AP reconnect stalls while remaining 100% wire-compatible with the
    immutable installed unixnu-wpa_supplicant binary:
    1. snapshot_build(): refresh jiffies and call cfg80211_bss_expire(rdev) under
       rdev->bss_lock; select up to 256 valid BSSs (ies->len <= 7800) by last-seen
       timestamp (entry->ts) while always preserving the connected BSSID and
       never reordering rdev->bss_list; stop cleanly at the 512 KiB memory cap
       instead of returning -ENOBUFS.
    2. scan(): pass NULL ssids when n_ssids == 0, skip 6 GHz on unscoped fallback
       scans so full scans finish well inside macOS airportd's 10.2 s join timeout,
       and refresh jiffies before stamping scan_start.
    3. nw_cfg80211_begin_attempt() & nw_cfg80211_set_power(): drop carrier and
       drain deferred mac80211/ath11k teardown work (bounded lx_pump + lx_idle +
       rcu_barrier) until both work and rdev->scan_req / rdev->scan_msg clear
       BEFORE bumping generation++ (returning -EBUSY to retry rather than
       reopening early if a scan/message is still pending).
    """
    edits = (
        (
            "  request->req.ssids = (void *)((u8 *)request + ssid_offset);\n"
            "  request->req.n_ssids = ssid_bytes / 33;",
            "  request->req.n_ssids = ssid_bytes / 33;\n"
            "  request->req.ssids = request->req.n_ssids ? (void *)((u8 *)request + ssid_offset) : NULL;",
        ),
        (
            "    request->req.rates[band] = (1U << supported->n_bitrates) - 1;\n"
            "    if (freq_bytes) continue;",
            "    request->req.rates[band] = (1U << supported->n_bitrates) - 1;\n"
            "    if (freq_bytes || band == NL80211_BAND_6GHZ) continue;",
        ),
        (
            "  request->req.scan_start = jiffies; request->req.tsf_report_link_id = -1;",
            "  (void)lx_now_ms();\n"
            "  request->req.scan_start = jiffies; request->req.tsf_report_link_id = -1;",
        ),
        (
            "  rcu_read_lock(); spin_lock_bh(&rdev->bss_lock);\n"
            "  struct cfg80211_internal_bss *entry;\n"
            "  list_for_each_entry(entry, &rdev->bss_list, list) {\n"
            "    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);\n"
            "    if (!ies || !entry->pub.channel) continue;\n"
            "    if (count == 256 || ies->len > 7800 || memory + sizeof(struct bss_snapshot) + ies->len + 192 > 512 * 1024) {\n"
            "      result = -ENOBUFS; break;\n"
            "    }\n"
            "    struct bss_snapshot *item = kmalloc(sizeof(*item) + ies->len + 192, GFP_ATOMIC);\n"
            "    if (!item) { result = -ENOMEM; break; }",
            "  struct bss_pick { struct cfg80211_internal_bss *bss; bool joined; };\n"
            "  struct bss_pick *picked = kmalloc(256 * sizeof(*picked), GFP_ATOMIC);\n"
            "  if (!picked) return -ENOMEM;\n"
            "  unsigned picked_count = 0;\n"
            "  (void)lx_now_ms();\n"
            "  rcu_read_lock(); spin_lock_bh(&rdev->bss_lock);\n"
            "  cfg80211_bss_expire(rdev);\n"
            "  const struct wireless_dev *wdev = primary ? primary->ieee80211_ptr : NULL;\n"
            "  bool has_joined = wdev && wdev->connected;\n"
            "  struct cfg80211_internal_bss *entry;\n"
            "  list_for_each_entry(entry, &rdev->bss_list, list) {\n"
            "    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);\n"
            "    if (!ies || !entry->pub.channel || ies->len > 7800) continue;\n"
            "    bool joined = has_joined &&\n"
            "      (wdev->links[0].client.current_bss == entry ||\n"
            "       ether_addr_equal(entry->pub.bssid, wdev->u.client.connected_addr));\n"
            "    if (picked_count == 256) {\n"
            "      struct bss_pick *tail_pick = &picked[255];\n"
            "      bool newer = joined != tail_pick->joined ? joined :\n"
            "        (long)(entry->ts - tail_pick->bss->ts) > 0;\n"
            "      if (!newer) continue;\n"
            "    }\n"
            "    unsigned pos = picked_count < 256 ? picked_count++ : 255;\n"
            "    while (pos > 0) {\n"
            "      bool newer = joined != picked[pos - 1].joined ? joined :\n"
            "        (long)(entry->ts - picked[pos - 1].bss->ts) > 0;\n"
            "      if (!newer) break;\n"
            "      picked[pos] = picked[pos - 1];\n"
            "      pos--;\n"
            "    }\n"
            "    picked[pos].bss = entry;\n"
            "    picked[pos].joined = joined;\n"
            "  }\n"
            "  for (unsigned idx = 0; idx < picked_count; idx++) {\n"
            "    entry = picked[idx].bss;\n"
            "    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);\n"
            "    if (!ies || !entry->pub.channel || ies->len > 7800) continue;\n"
            "    if (count == 256 || memory + sizeof(struct bss_snapshot) + ies->len + 192 > 512 * 1024)\n"
            "      break;\n"
            "    struct bss_snapshot *item = kmalloc(sizeof(*item) + ies->len + 192, GFP_ATOMIC);\n"
            "    if (!item) { result = -ENOMEM; break; }",
        ),
        (
            "  spin_unlock_bh(&rdev->bss_lock); rcu_read_unlock();\n"
            "  if (result) snapshot_free();\n"
            "  return result;\n"
            "}",
            "  spin_unlock_bh(&rdev->bss_lock); rcu_read_unlock();\n"
            "  kfree(picked);\n"
            "  if (result) snapshot_free();\n"
            "  return result;\n"
            "}",
        ),
        (
            "int nw_cfg80211_begin_attempt(void) {\n"
            "  if (!owner || !primary) return -ENOTCONN;\n"
            "  if (!radio_enabled) return -ERFKILL;\n"
            "  rtnl_lock(); dev_close(primary); generation++; snapshot_free();\n"
            "  int result = dev_open(primary, NULL); rtnl_unlock();\n"
            "  return result;\n"
            "}",
            "static bool teardown_scan_pending(void) {\n"
            "  if (!primary || !primary->ieee80211_ptr || !primary->ieee80211_ptr->wiphy) return false;\n"
            "  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);\n"
            "  return rdev->scan_req != NULL || rdev->scan_msg != NULL;\n"
            "}\n"
            "static bool teardown_drain(void) {\n"
            "  for (unsigned drain = 0; drain < 64; drain++) {\n"
            "    bool ran = lx_pump() != 0;\n"
            "    bool pending = teardown_scan_pending();\n"
            "    if (!ran && !pending) break;\n"
            "    if (!ran && pending) lx_idle(1);\n"
            "  }\n"
            "  rcu_barrier();\n"
            "  return !teardown_scan_pending();\n"
            "}\n"
            "int nw_cfg80211_begin_attempt(void) {\n"
            "  if (!owner || !primary) return -ENOTCONN;\n"
            "  if (!radio_enabled) return -ERFKILL;\n"
            "  rtnl_lock();\n"
            "  if (netif_running(primary)) { dev_close(primary); netif_carrier_off(primary); }\n"
            "  snapshot_free(); rtnl_unlock();\n"
            "  bool drained = teardown_drain();\n"
            "  rtnl_lock();\n"
            "  if (!owner || !primary) { rtnl_unlock(); return -ENOTCONN; }\n"
            "  if (!radio_enabled) { rtnl_unlock(); return -ERFKILL; }\n"
            "  if (!drained || teardown_scan_pending()) { rtnl_unlock(); return -EBUSY; }\n"
            "  generation++; snapshot_free();\n"
            "  int result = dev_open(primary, NULL); rtnl_unlock();\n"
            "  return result;\n"
            "}",
        ),
        (
            "int nw_cfg80211_set_power(int enabled) {\n"
            "  if (!primary) return -ENODEV;\n"
            "  if (radio_enabled == !!enabled && (!enabled || netif_running(primary))) return 0;\n"
            "  rtnl_lock();\n"
            "  if (!enabled) { radio_enabled = false; dev_close(primary); }\n"
            "  generation++; snapshot_free();\n"
            "  int result = enabled ? dev_open(primary, NULL) : 0;\n"
            "  if (enabled) radio_enabled = result == 0;\n"
            "  rtnl_unlock(); return result;\n"
            "}",
            "int nw_cfg80211_set_power(int enabled) {\n"
            "  if (!primary) return -ENODEV;\n"
            "  if (radio_enabled == !!enabled && (!enabled || netif_running(primary)) && !teardown_scan_pending()) return 0;\n"
            "  rtnl_lock();\n"
            "  if (!enabled) {\n"
            "    radio_enabled = false;\n"
            "    if (netif_running(primary)) { dev_close(primary); netif_carrier_off(primary); }\n"
            "    snapshot_free(); rtnl_unlock();\n"
            "    bool drained = teardown_drain();\n"
            "    rtnl_lock();\n"
            "    if (!primary) { rtnl_unlock(); return -ENODEV; }\n"
            "    if (!drained || teardown_scan_pending()) { rtnl_unlock(); return -EBUSY; }\n"
            "  } else if (teardown_scan_pending()) {\n"
            "    rtnl_unlock();\n"
            "    bool drained = teardown_drain();\n"
            "    rtnl_lock();\n"
            "    if (!primary) { rtnl_unlock(); return -ENODEV; }\n"
            "    if (!drained || teardown_scan_pending()) { rtnl_unlock(); return -EBUSY; }\n"
            "  }\n"
            "  generation++; snapshot_free();\n"
            "  int result = enabled ? dev_open(primary, NULL) : 0;\n"
            "  if (enabled) radio_enabled = result == 0;\n"
            "  rtnl_unlock(); return result;\n"
            "}",
        ),
    )
    for old, new in edits:
        require(src.count(old) == 1, "Ath12kWifi nw_cfg80211_control.c drift: " + old[:48])
        src = src.replace(old, new, 1)
    return src


def adapt_mainline(src):
    """Keep macOS airportd in charge of network selection after link loss/join reject
    so unixnu-wpa_supplicant does not run autonomous background reconnect scan storms
    during lid standby; select UI snapshot entries by last-seen time while preserving
    the joined BSSID without reordering rdev->bss_list; retry deferred radio power
    transitions when teardown returns -EBUSY."""
    edits = (
        (
            "  struct cfg80211_internal_bss *entry;\n"
            "  rcu_read_lock(); spin_lock_bh(&rdev->bss_lock); lx_shared_spin_lock(&boundary_lock);\n"
            "  bss_count = 0;\n"
            "  u64 now = lx_boottime_ns() / 1000000ULL;\n"
            "  list_for_each_entry(entry, &rdev->bss_list, list) {\n"
            "    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);\n"
            "    if (!ies || !entry->pub.channel) continue;\n"
            "    /* The joined network always has a place: the last one when the list is full. */\n"
            "    bool joined = status.state >= NW_STA_AUTH && ether_addr_equal(entry->pub.bssid, status.bssid);\n"
            "    u64 heard = heard_at(entry->ts);\n"
            "    if (!joined && (bss_count == UI_BSS_MAX || (now > heard && now - heard > HELD_MS))) continue;\n"
            "    unsigned place = bss_count == UI_BSS_MAX ? UI_BSS_MAX - 1 : bss_count++;\n"
            "    struct nw_bss_info *out = &bsses[place]; memset(out, 0, sizeof(*out)); bss_heard[place] = heard;",
            "  struct cfg80211_internal_bss *entry;\n"
            "  static struct cfg80211_internal_bss *picked[UI_BSS_MAX];\n"
            "  static u64 picked_heard[UI_BSS_MAX];\n"
            "  static bool picked_joined[UI_BSS_MAX];\n"
            "  rcu_read_lock(); spin_lock_bh(&rdev->bss_lock); lx_shared_spin_lock(&boundary_lock);\n"
            "  bss_count = 0;\n"
            "  unsigned picked_count = 0;\n"
            "  u64 now = lx_boottime_ns() / 1000000ULL;\n"
            "  list_for_each_entry(entry, &rdev->bss_list, list) {\n"
            "    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);\n"
            "    if (!ies || !entry->pub.channel) continue;\n"
            "    bool joined = status.state >= NW_STA_AUTH && ether_addr_equal(entry->pub.bssid, status.bssid);\n"
            "    u64 heard = heard_at(entry->ts);\n"
            "    if (!joined && now > heard && now - heard > HELD_MS) continue;\n"
            "    if (picked_count == UI_BSS_MAX) {\n"
            "      unsigned last = UI_BSS_MAX - 1;\n"
            "      bool newer = joined != picked_joined[last] ? joined :\n"
            "        (heard != picked_heard[last] ? heard > picked_heard[last] :\n"
            "         (long)(entry->ts - picked[last]->ts) > 0);\n"
            "      if (!newer) continue;\n"
            "    }\n"
            "    unsigned pos = picked_count < UI_BSS_MAX ? picked_count++ : UI_BSS_MAX - 1;\n"
            "    while (pos > 0) {\n"
            "      bool newer = joined != picked_joined[pos - 1] ? joined :\n"
            "        (heard != picked_heard[pos - 1] ? heard > picked_heard[pos - 1] :\n"
            "         (long)(entry->ts - picked[pos - 1]->ts) > 0);\n"
            "      if (!newer) break;\n"
            "      picked[pos] = picked[pos - 1];\n"
            "      picked_heard[pos] = picked_heard[pos - 1];\n"
            "      picked_joined[pos] = picked_joined[pos - 1];\n"
            "      pos--;\n"
            "    }\n"
            "    picked[pos] = entry;\n"
            "    picked_heard[pos] = heard;\n"
            "    picked_joined[pos] = joined;\n"
            "  }\n"
            "  for (unsigned idx = 0; idx < picked_count; idx++) {\n"
            "    entry = picked[idx];\n"
            "    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);\n"
            "    unsigned place = bss_count++;\n"
            "    struct nw_bss_info *out = &bsses[place]; memset(out, 0, sizeof(*out)); bss_heard[place] = picked_heard[idx];",
        ),
        (
            "    } else {\n"
            "      nw_wifi_stats.last_err = result;\n"
            "      /* An unsuccessful enable remains off; a new UI request can retry it. */",
            "    } else if (result != -EBUSY) {\n"
            "      nw_wifi_stats.last_err = result;\n"
            "      /* An unsuccessful enable remains off; a new UI request can retry it. */",
        ),
        (
            "  case NW_CONTROL_ASSOC_RESULT: {\n"
            "    if (nw_control_get_u32(view, NW_CONTROL_ATTR_STATUS_CODE, &value) || value) {\n"
            "      join_waiting = false;\n"
            "      clear_connection(NW_STA_IDLE); status.result = NW_RES_REJECTED;",
            "  case NW_CONTROL_ASSOC_RESULT: {\n"
            "    if (nw_control_get_u32(view, NW_CONTROL_ATTR_STATUS_CODE, &value) || value) {\n"
            "      join_waiting = false;\n"
            "      if (!ui.operation) { memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_DISCONNECT_REQUEST; }\n"
            "      clear_connection(NW_STA_IDLE); status.result = NW_RES_REJECTED;",
        ),
        (
            "  case NW_CONTROL_DISCONNECTED: {\n"
            "    bool notify = status.state == NW_STA_UP;\n"
            "    bool failed_join = join_waiting; join_waiting = false;\n"
            "    clear_connection(status.state == NW_STA_OFF ? NW_STA_OFF : NW_STA_IDLE); epoch++;",
            "  case NW_CONTROL_DISCONNECTED: {\n"
            "    bool notify = status.state == NW_STA_UP;\n"
            "    bool failed_join = join_waiting; join_waiting = false;\n"
            "    if ((notify || failed_join || status.state >= NW_STA_AUTH) && !ui.operation) {\n"
            "      memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_DISCONNECT_REQUEST;\n"
            "    }\n"
            "    clear_connection(status.state == NW_STA_OFF ? NW_STA_OFF : NW_STA_IDLE); epoch++;",
        ),
        (
            "    if (result) {\n"
            "      join_waiting = false;\n"
            "      clear_connection(NW_STA_IDLE); status.result = status_result(result);",
            "    if (result) {\n"
            "      join_waiting = false;\n"
            "      if (!ui.operation) { memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_DISCONNECT_REQUEST; }\n"
            "      clear_connection(NW_STA_IDLE); status.result = status_result(result);",
        ),
        (
            "    if (!result) result = nw_cfg80211_event_send(&b);\n"
            "    if (!result) {\n"
            "      lx_shared_spin_lock(&boundary_lock);\n"
            "      if (!memcmp(&ui, &pending, sizeof(ui))) {\n"
            "        memzero_explicit(&ui, sizeof(ui));\n"
            "        if (pending.operation == NW_CONTROL_SCAN_REQUEST && status.state == NW_STA_IDLE) status.state = NW_STA_SCANNING;\n"
            "        if (pending.operation == NW_CONTROL_JOIN_REQUEST) { status.state = NW_STA_AUTH; status.result = NW_RES_OK; epoch++; }\n"
            "      }\n"
            "      lx_shared_spin_unlock(&boundary_lock);\n"
            "    }",
            "    if (!result) result = nw_cfg80211_event_send(&b);\n"
            "    bool clear_ui = !result ||\n"
            "                    (pending.operation == NW_CONTROL_DISCONNECT_REQUEST && (result == -ENOTCONN || result == -ERFKILL));\n"
            "    if (clear_ui) {\n"
            "      lx_shared_spin_lock(&boundary_lock);\n"
            "      if (!memcmp(&ui, &pending, sizeof(ui))) {\n"
            "        memzero_explicit(&ui, sizeof(ui));\n"
            "        if (!result && pending.operation == NW_CONTROL_SCAN_REQUEST && status.state == NW_STA_IDLE) status.state = NW_STA_SCANNING;\n"
            "        if (!result && pending.operation == NW_CONTROL_JOIN_REQUEST) { status.state = NW_STA_AUTH; status.result = NW_RES_OK; epoch++; }\n"
            "      }\n"
            "      lx_shared_spin_unlock(&boundary_lock);\n"
            "    }",
        ),
    )
    for old, new in edits:
        require(src.count(old) == 1, "Ath12kWifi nw_mainline.c drift: " + old[:48])
        src = src.replace(old, new, 1)
    return src


def adapt_netdev(src):
    """Clear stale stopped TX subqueue bits on interface open/close so reconnects
    never inherit wedged queues."""
    edits = (
        (
            "  int result = notifier_to_errno(notify_device(dev, NETDEV_PRE_UP));\n"
            "  if (result) return result;\n"
            "  dev->running = true;",
            "  int result = notifier_to_errno(notify_device(dev, NETDEV_PRE_UP));\n"
            "  if (result) return result;\n"
            "  dev->stopped_queues = 0;\n"
            "  dev->running = true;",
        ),
        (
            "  if (dev->netdev_ops && dev->netdev_ops->ndo_stop) dev->netdev_ops->ndo_stop(dev);\n"
            "  dev->flags &= ~IFF_UP; notify_device(dev, NETDEV_DOWN); return 0;",
            "  if (dev->netdev_ops && dev->netdev_ops->ndo_stop) dev->netdev_ops->ndo_stop(dev);\n"
            "  dev->stopped_queues = 0;\n"
            "  dev->flags &= ~IFF_UP; notify_device(dev, NETDEV_DOWN); return 0;",
        ),
    )
    for old, new in edits:
        require(src.count(old) == 1, "Ath12kWifi nw_netdev.c drift: " + old[:48])
        src = src.replace(old, new, 1)
    return src


def adapt_control_hdr_ps(src):
    """Declare worker-only STA power-save control helper."""
    old = "int nw_cfg80211_set_power(int enabled);\n"
    new = (
        "int nw_cfg80211_set_power(int enabled);\n"
        "int nw_cfg80211_set_power_save(int enabled, int timeout_ms);\n"
    )
    require(src.count(old) == 1, "Ath12kWifi nw_cfg80211_control.h drift")
    return src.replace(old, new, 1)


def adapt_control_ps(src):
    """Expose worker-only STA power-save application under rtnl_lock + wiphy_lock.
    Always clamps inactivity timeout to [100, 10000] ms (never 0) and updates
    wdev->ps / wdev->ps_timeout so NETDEV_UP across reconnects/radio toggles
    preserves the active STA BMPS policy."""
    old = (
        "  int result = enabled ? dev_open(primary, NULL) : 0;\n"
        "  if (enabled) radio_enabled = result == 0;\n"
        "  rtnl_unlock(); return result;\n"
        "}\n"
    )
    new = (
        "  int result = enabled ? dev_open(primary, NULL) : 0;\n"
        "  if (enabled) radio_enabled = result == 0;\n"
        "  rtnl_unlock(); return result;\n"
        "}\n"
        "int nw_cfg80211_set_power_save(int enabled, int timeout_ms) {\n"
        "  if (!primary || !primary->registered || !primary->ieee80211_ptr || !primary->ieee80211_ptr->wiphy)\n"
        "    return -ENODEV;\n"
        "  if (timeout_ms < 100) timeout_ms = 100;\n"
        "  else if (timeout_ms > 10000) timeout_ms = 10000;\n"
        "  rtnl_lock();\n"
        "  if (!primary || !primary->registered || !primary->ieee80211_ptr || !primary->ieee80211_ptr->wiphy) {\n"
        "    rtnl_unlock(); return -ENODEV;\n"
        "  }\n"
        "  struct wireless_dev *wdev = primary->ieee80211_ptr;\n"
        "  struct cfg80211_registered_device *rdev = wiphy_to_rdev(wdev->wiphy);\n"
        "  if (!rdev->ops || !rdev->ops->set_power_mgmt) { rtnl_unlock(); return -EOPNOTSUPP; }\n"
        "  wiphy_lock(&rdev->wiphy);\n"
        "  bool want = !!enabled;\n"
        "  int result = 0;\n"
        "  if (netif_running(primary))\n"
        "    result = rdev->ops->set_power_mgmt(&rdev->wiphy, primary, want, timeout_ms);\n"
        "  if (!result) {\n"
        "    wdev->ps = want;\n"
        "    wdev->ps_timeout = timeout_ms;\n"
        "  }\n"
        "  wiphy_unlock(&rdev->wiphy);\n"
        "  rtnl_unlock();\n"
        "  return result;\n"
        "}\n"
    )
    require(src.count(old) == 1, "Ath12kWifi nw_cfg80211_control.c ps drift")
    return src.replace(old, new, 1)


def adapt_mainline_ps(src):
    """Queue STA BMPS policy updates onto the wireless worker thread and expose
    lock-guarded WCN6855 firmware PS status snapshots (nw_wifi_set_power_save,
    nw_wifi_ps_status_get, and internal nw_mainline_ps_applied callback)."""
    edits = (
        (
            "static struct { bool pending, enabled; unsigned revision; } radio;\n",
            "static struct { bool pending, enabled; unsigned revision; } radio;\n"
            "struct nw_wifi_ps_status {\n"
            "  u8 want_enabled, hw_enabled, pending, reserved;\n"
            "  u32 want_timeout_ms, hw_timeout_ms;\n"
            "  u32 enable_count, disable_count, error_count;\n"
            "  s32 last_err;\n"
            "};\n"
            "static struct {\n"
            "  bool pending, enabled, hw_enabled;\n"
            "  u32 timeout_ms, hw_timeout_ms, revision;\n"
            "  u32 enable_count, disable_count, error_count;\n"
            "  s32 last_err;\n"
            "} ps_state;\n"
            "static u32 ps_change_seq;\n",
        ),
        (
            "  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0;\n",
            "  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0;\n"
            "  memset(&ps_state, 0, sizeof(ps_state)); ps_state.timeout_ms = 1500u;\n"
            "  __atomic_store_n(&ps_change_seq, 1u, __ATOMIC_RELEASE);\n",
        ),
        (
            "void nw_wifi_power(int enabled) {\n"
            "  lx_shared_spin_lock(&boundary_lock); memzero_explicit(&ui, sizeof(ui));\n"
            "  radio.pending = true; radio.enabled = !!enabled; radio.revision++;\n"
            "  join_waiting = false;\n"
            "  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }\n"
            "  clear_connection(enabled ? NW_STA_IDLE : NW_STA_OFF); epoch++; lx_shared_spin_unlock(&boundary_lock);\n"
            "}\n",
            "void nw_wifi_power(int enabled) {\n"
            "  lx_shared_spin_lock(&boundary_lock); memzero_explicit(&ui, sizeof(ui));\n"
            "  radio.pending = true; radio.enabled = !!enabled; radio.revision++;\n"
            "  join_waiting = false;\n"
            "  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }\n"
            "  clear_connection(enabled ? NW_STA_IDLE : NW_STA_OFF); epoch++; lx_shared_spin_unlock(&boundary_lock);\n"
            "  __atomic_add_fetch(&ps_change_seq, 1u, __ATOMIC_RELEASE);\n"
            "}\n"
            "u32 nw_wifi_ps_seq(void) {\n"
            "  return __atomic_load_n(&ps_change_seq, __ATOMIC_ACQUIRE);\n"
            "}\n"
            "int nw_wifi_set_power_save(int enabled, int timeout_ms) {\n"
            "  if (timeout_ms < 100) timeout_ms = 100;\n"
            "  else if (timeout_ms > 10000) timeout_ms = 10000;\n"
            "  lx_shared_spin_lock(&boundary_lock);\n"
            "  if (stopping) { lx_shared_spin_unlock(&boundary_lock); return -ENODEV; }\n"
            "  ps_state.enabled = !!enabled;\n"
            "  ps_state.timeout_ms = (u32)timeout_ms;\n"
            "  ps_state.pending = true;\n"
            "  ps_state.revision++;\n"
            "  lx_shared_spin_unlock(&boundary_lock);\n"
            "  __atomic_add_fetch(&ps_change_seq, 1u, __ATOMIC_RELEASE);\n"
            "  return 0;\n"
            "}\n"
            "void nw_wifi_ps_status_get(struct nw_wifi_ps_status *out) {\n"
            "  if (!out) return;\n"
            "  lx_shared_spin_lock(&boundary_lock);\n"
            "  out->want_enabled = ps_state.enabled ? 1u : 0u;\n"
            "  out->hw_enabled = ps_state.hw_enabled ? 1u : 0u;\n"
            "  out->pending = ps_state.pending ? 1u : 0u;\n"
            "  out->reserved = 0u;\n"
            "  out->want_timeout_ms = ps_state.timeout_ms;\n"
            "  out->hw_timeout_ms = ps_state.hw_timeout_ms;\n"
            "  out->enable_count = ps_state.enable_count;\n"
            "  out->disable_count = ps_state.disable_count;\n"
            "  out->error_count = ps_state.error_count;\n"
            "  out->last_err = ps_state.last_err;\n"
            "  lx_shared_spin_unlock(&boundary_lock);\n"
            "}\n"
            "void nw_mainline_ps_applied(int enabled, unsigned timeout_ms, int err) {\n"
            "  lx_shared_spin_lock(&boundary_lock);\n"
            "  if (!err) {\n"
            "    ps_state.hw_enabled = !!enabled;\n"
            "    ps_state.hw_timeout_ms = enabled ? timeout_ms : 0u;\n"
            "    if (enabled) ps_state.enable_count++;\n"
            "    else ps_state.disable_count++;\n"
            "    ps_state.last_err = 0;\n"
            "  } else {\n"
            "    ps_state.error_count++;\n"
            "    ps_state.last_err = err;\n"
            "  }\n"
            "  lx_shared_spin_unlock(&boundary_lock);\n"
            "  __atomic_add_fetch(&ps_change_seq, 1u, __ATOMIC_RELEASE);\n"
            "}\n",
        ),
        (
            "      lx_shared_spin_lock(&boundary_lock); if (radio.revision == power_revision) radio.pending = false; lx_shared_spin_unlock(&boundary_lock);\n",
            "      lx_shared_spin_lock(&boundary_lock);\n"
            "      if (radio.revision == power_revision) radio.pending = false;\n"
            "      if (!power_enabled) { ps_state.hw_enabled = false; ps_state.hw_timeout_ms = 0u; }\n"
            "      lx_shared_spin_unlock(&boundary_lock);\n"
            "      if (!power_enabled) __atomic_add_fetch(&ps_change_seq, 1u, __ATOMIC_RELEASE);\n",
        ),
        (
            "  struct ui_request pending;\n",
            "  bool ps_pending, ps_enabled, ps_radio_busy; u32 ps_timeout_ms, ps_revision, ps_err_before;\n"
            "  lx_shared_spin_lock(&boundary_lock);\n"
            "  ps_pending = ps_state.pending; ps_enabled = ps_state.enabled;\n"
            "  ps_timeout_ms = ps_state.timeout_ms; ps_revision = ps_state.revision;\n"
            "  ps_err_before = ps_state.error_count;\n"
            "  ps_radio_busy = radio.pending;\n"
            "  lx_shared_spin_unlock(&boundary_lock);\n"
            "  if (ps_pending && !ps_radio_busy) {\n"
            "    int ps_res = nw_cfg80211_set_power_save(ps_enabled ? 1 : 0, (int)ps_timeout_ms);\n"
            "    bool ps_wmi_err = false, ps_seq_bump = false; s32 ps_wmi_rc = 0;\n"
            "    lx_shared_spin_lock(&boundary_lock);\n"
            "    if (!ps_res) {\n"
            "      if (ps_state.revision == ps_revision) ps_state.pending = false;\n"
            "      if (ps_state.error_count == ps_err_before) {\n"
            "        ps_state.last_err = 0;\n"
            "      } else {\n"
            "        ps_wmi_err = true;\n"
            "        ps_wmi_rc = ps_state.last_err;\n"
            "      }\n"
            "      ps_seq_bump = true;\n"
            "    } else if (ps_res != -ENODEV && ps_res != -EBUSY) {\n"
            "      if (ps_state.revision == ps_revision) ps_state.pending = false;\n"
            "      ps_state.error_count++;\n"
            "      ps_state.last_err = ps_res;\n"
            "      ps_seq_bump = true;\n"
            "    }\n"
            "    lx_shared_spin_unlock(&boundary_lock);\n"
            "    if (ps_seq_bump) __atomic_add_fetch(&ps_change_seq, 1u, __ATOMIC_RELEASE);\n"
            "    if (!ps_res && !ps_wmi_err)\n"
            "      lx_log(6, \"wifi: sta ps %s (%u ms)\", ps_enabled ? \"enabled\" : \"disabled\", ps_timeout_ms);\n"
            "    else if (ps_wmi_err)\n"
            "      lx_log(4, \"wifi: sta ps wmi error: %d\", ps_wmi_rc);\n"
            "    else if (ps_res != -ENODEV && ps_res != -EBUSY)\n"
            "      lx_log(4, \"wifi: sta ps request failed: %d\", ps_res);\n"
            "  }\n"
            "  struct ui_request pending;\n",
        ),
    )
    for old, new in edits:
        require(src.count(old) == 1, "Ath12kWifi nw_mainline.c ps drift: " + old[:48])
        src = src.replace(old, new, 1)
    return src


def adapt_mac80211_ps(src):
    """Propagate dynamic_ps_forced_timeout into hw.conf.dynamic_ps_timeout for
    SUPPORTS_DYNAMIC_PS drivers (ath11k), and notify BSS_CHANGED_PS when the
    inactivity timeout changes while STA PS is already active."""
    old = (
        "\tsdata->u.mgd.powersave = enabled;\n"
        "\tlocal->dynamic_ps_forced_timeout = timeout;\n"
        "\n"
        "\t/* no change, but if automatic follow powersave */\n"
        "\tfor (link_id = 0; link_id < ARRAY_SIZE(sdata->link); link_id++) {\n"
        "\t\tstruct ieee80211_link_data *link;\n"
        "\n"
        "\t\tlink = sdata_dereference(sdata->link[link_id], sdata);\n"
        "\n"
        "\t\tif (!link)\n"
        "\t\t\tcontinue;\n"
        "\t\t__ieee80211_request_smps_mgd(sdata, link,\n"
        "\t\t\t\t\t     link->u.mgd.req_smps);\n"
        "\t}\n"
        "\n"
        "\tif (ieee80211_hw_check(&local->hw, SUPPORTS_DYNAMIC_PS))\n"
        "\t\tieee80211_hw_config(local, -1, IEEE80211_CONF_CHANGE_PS);\n"
        "\n"
        "\tieee80211_recalc_ps(local);\n"
        "\tieee80211_recalc_ps_vif(sdata);\n"
    )
    new = (
        "\tbool timeout_changed = (timeout != local->dynamic_ps_forced_timeout);\n"
        "\tbool was_ps = sdata->vif.cfg.ps;\n"
        "\n"
        "\tsdata->u.mgd.powersave = enabled;\n"
        "\tlocal->dynamic_ps_forced_timeout = timeout;\n"
        "\n"
        "\t/* no change, but if automatic follow powersave */\n"
        "\tfor (link_id = 0; link_id < ARRAY_SIZE(sdata->link); link_id++) {\n"
        "\t\tstruct ieee80211_link_data *link;\n"
        "\n"
        "\t\tlink = sdata_dereference(sdata->link[link_id], sdata);\n"
        "\n"
        "\t\tif (!link)\n"
        "\t\t\tcontinue;\n"
        "\t\t__ieee80211_request_smps_mgd(sdata, link,\n"
        "\t\t\t\t\t     link->u.mgd.req_smps);\n"
        "\t}\n"
        "\n"
        "\tif (ieee80211_hw_check(&local->hw, SUPPORTS_DYNAMIC_PS)) {\n"
        "\t\tlocal->hw.conf.dynamic_ps_timeout = timeout > 0 ? timeout : 0;\n"
        "\t\tieee80211_hw_config(local, -1, IEEE80211_CONF_CHANGE_PS);\n"
        "\t}\n"
        "\n"
        "\tieee80211_recalc_ps(local);\n"
        "\tieee80211_recalc_ps_vif(sdata);\n"
        "\tif (timeout_changed && was_ps && sdata->vif.cfg.ps &&\n"
        "\t    ieee80211_hw_check(&local->hw, SUPPORTS_DYNAMIC_PS))\n"
        "\t\tieee80211_vif_cfg_change_notify(sdata, BSS_CHANGED_PS);\n"
    )
    require(src.count(old) == 1, "Linux mac80211/cfg.c ieee80211_set_power_mgmt drift")
    return src.replace(old, new, 1)


def adapt_ath11k_ps(src):
    """Enforce WCN6855/QCA6390 WMI_STA_PS_PARAM_INACTIVITY_TIME >= 100 ms (never 0)
    even when dynamic_ps_timeout or AP beacon_int is 0/short, and report real WMI
    PS enable/disable outcomes to nw_mainline_ps_applied()."""
    old = (
        "\tif (enable_ps) {\n"
        "\t\tpsmode = WMI_STA_PS_MODE_ENABLED;\n"
        "\t\tparam = WMI_STA_PS_PARAM_INACTIVITY_TIME;\n"
        "\n"
        "\t\ttimeout = conf->dynamic_ps_timeout;\n"
        "\t\tif (timeout == 0) {\n"
        "\t\t\t/* firmware doesn't like 0 */\n"
        "\t\t\ttimeout = ieee80211_tu_to_usec(vif->bss_conf.beacon_int) / 1000;\n"
        "\t\t}\n"
        "\n"
        "\t\tret = ath11k_wmi_set_sta_ps_param(ar, arvif->vdev_id, param,\n"
        "\t\t\t\t\t\t  timeout);\n"
        "\t\tif (ret) {\n"
        "\t\t\tath11k_warn(ar->ab, \"failed to set inactivity time for vdev %d: %i\\n\",\n"
        "\t\t\t\t    arvif->vdev_id, ret);\n"
        "\t\t\treturn ret;\n"
        "\t\t}\n"
        "\t} else {\n"
        "\t\tpsmode = WMI_STA_PS_MODE_DISABLED;\n"
        "\t}\n"
        "\n"
        "\tath11k_dbg(ar->ab, ATH11K_DBG_MAC, \"vdev %d psmode %s\\n\",\n"
        "\t\t   arvif->vdev_id, psmode ? \"enable\" : \"disable\");\n"
        "\n"
        "\tret = ath11k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, psmode);\n"
        "\tif (ret) {\n"
        "\t\tath11k_warn(ar->ab, \"failed to set sta power save mode %d for vdev %d: %d\\n\",\n"
        "\t\t\t    psmode, arvif->vdev_id, ret);\n"
        "\t\treturn ret;\n"
        "\t}\n"
        "\n"
        "\treturn 0;\n"
    )
    new = (
        "\textern void nw_mainline_ps_applied(int enabled, unsigned timeout_ms, int err);\n"
        "\ttimeout = 0;\n"
        "\tif (enable_ps) {\n"
        "\t\tpsmode = WMI_STA_PS_MODE_ENABLED;\n"
        "\t\tparam = WMI_STA_PS_PARAM_INACTIVITY_TIME;\n"
        "\n"
        "\t\ttimeout = conf->dynamic_ps_timeout;\n"
        "\t\tif (timeout <= 0) {\n"
        "\t\t\t/* firmware doesn't like 0 */\n"
        "\t\t\ttimeout = ieee80211_tu_to_usec(vif->bss_conf.beacon_int) / 1000;\n"
        "\t\t}\n"
        "\t\tif (timeout < 100)\n"
        "\t\t\ttimeout = 100;\n"
        "\t\telse if (timeout > 10000)\n"
        "\t\t\ttimeout = 10000;\n"
        "\n"
        "\t\tret = ath11k_wmi_set_sta_ps_param(ar, arvif->vdev_id, param,\n"
        "\t\t\t\t\t\t  timeout);\n"
        "\t\tif (ret) {\n"
        "\t\t\tnw_mainline_ps_applied(1, (unsigned)timeout, ret);\n"
        "\t\t\tath11k_warn(ar->ab, \"failed to set inactivity time for vdev %d: %i\\n\",\n"
        "\t\t\t\t    arvif->vdev_id, ret);\n"
        "\t\t\treturn ret;\n"
        "\t\t}\n"
        "\t} else {\n"
        "\t\tpsmode = WMI_STA_PS_MODE_DISABLED;\n"
        "\t}\n"
        "\n"
        "\tath11k_dbg(ar->ab, ATH11K_DBG_MAC, \"vdev %d psmode %s\\n\",\n"
        "\t\t   arvif->vdev_id, psmode ? \"enable\" : \"disable\");\n"
        "\n"
        "\tret = ath11k_wmi_pdev_set_ps_mode(ar, arvif->vdev_id, psmode);\n"
        "\tnw_mainline_ps_applied(enable_ps ? 1 : 0, enable_ps ? (unsigned)timeout : 0u, ret);\n"
        "\tif (ret) {\n"
        "\t\tath11k_warn(ar->ab, \"failed to set sta power save mode %d for vdev %d: %d\\n\",\n"
        "\t\t\t    psmode, arvif->vdev_id, ret);\n"
        "\t\treturn ret;\n"
        "\t}\n"
        "\n"
        "\treturn 0;\n"
    )
    require(src.count(old) == 1, "Linux ath11k/mac.c ath11k_mac_vif_setup_ps drift")
    return src.replace(old, new, 1)


def adapt_digest():
    import inspect
    h = hashlib.sha256()
    h.update((ROOT / "board/gaokun3/native/GaokunAthState.c").read_bytes())
    h.update(bytes([os.environ.get("GAOKUN_WLFW_RELOAD") == "1"]))
    for fn in (
        adapt_control,
        adapt_control_hdr_ps,
        adapt_control_ps,
        adapt_mainline,
        adapt_mainline_ps,
        adapt_netdev,
        adapt_mac80211_ps,
        adapt_ath11k_ps,
        prepare_shadow_timer,
        prepare_wlfw,
        prepare_mhi_reload,
    ):
        h.update(inspect.getsource(fn).encode())
    return h.hexdigest()


def adapt_core(mod):
    for rel, fn in (
        ("src/nw_cfg80211_control.h", adapt_control_hdr_ps),
        ("src/nw_cfg80211_control.c", adapt_control),
        ("src/nw_cfg80211_control.c", adapt_control_ps),
        ("src/nw_mainline.c", adapt_mainline),
        ("src/nw_mainline.c", adapt_mainline_ps),
        ("src/nw_netdev.c", adapt_netdev),
        ("out/mac80211/cfg.c", adapt_mac80211_ps),
        ("out/ath11k-src/mac.c", adapt_ath11k_ps),
    ):
        path = mod / rel
        content = path.read_text()
        if path.is_symlink():
            path.unlink()
        path.write_text(fn(content))


def output(*cmd):
    return sp.check_output(cmd, text=True).strip()


def recipe(gts, temp):
    # Use the exact upstream object list, per-source flags and symbol namespacing.
    # Leave out the SM8450 PCIe, MMIO, MSI, firmware and en0 implementations.
    src = gts / "scripts/build-gts8-wifi.py"
    require(hashlib.sha256(src.read_bytes()).hexdigest() == RECIPE_HASH, "Review upstream build recipe first")
    text = src.read_text()
    imports = text[text.index("import hashlib"):text.index("from kernel_target")]
    build = text[text.index("clang = subprocess.check_output"):text.index("for name in ('Gts8WifiStack'")]
    # Match the kernel function-pointer ABI even on Clang builds where
    # -mkernel alone does not enable type discrimination for arm64e.
    require(build.count("jobs = []") == 1, "Expected a single ath11k compile list")
    build = build.replace("jobs = []", "flags.append('-fptrauth-function-pointer-type-discrimination')\njobs = []", 1)
    # Remove this run's private scratch path from the driver's __FILE__ strings.
    build = build.replace("jobs = []", "flags.append('-ffile-prefix-map=' + str(OUT) + '=.')\njobs = []", 1)
    script = temp / "compile.py"
    script.write_text(imports + f"""
TRIPLE = {TARGET!r}
OUT = Path(__file__).parent
module = OUT / 'module'
objects = []
def require(ok, reason):
    if not ok:
        raise SystemExit(reason)
""" + build)
    sp.run([sys.executable, "-B", script], check=True)


def check(temp):
    native = ROOT / ".build/native"
    cand = native / "candidate"
    objects = sorted((temp / "driver").glob("*.o"))
    require(len(objects) == 110, "Unexpected number of upstream objects")
    joined = temp / "core.o"
    sp.run(["xcrun", "ld", "-arch", "arm64e", "-r", "-platform_version", "ios",
            "27.0", "27.0", "-o", joined, *objects], check=True)
    nm = Path(output("brew", "--prefix", "llvm")) / "bin/llvm-nm"
    def defined(path):
        return set(output(nm, "-gj", "--defined-only", path).splitlines())
    core = defined(joined)
    needed = set(output(nm, "-uj", joined).splitlines()) - core
    if cand.is_file():
        sha = cand.read_text().strip()
        kernel = native / sha / "kernel.macho"
        require(hashlib.sha256(kernel.read_bytes()).hexdigest() == sha, "Native candidate digest mismatch")
        have = defined(kernel)
        require(not needed - have, f"Missing imports: {sorted(needed - have)}")
        require(not core & have or "_gaokun_ath_report" in have, "Unexpected core symbols in kernel")
    else:
        sha = "bootstrap"
    for api in ("start", "step", "scan", "connect", "tx_packet", "poll", "stop"):
        require("_nw_wifi_" + api in core, f"Missing upstream API {api}")
    archive = temp / "libAth11kCore.a"
    sp.run(["xcrun", "ar", "rcs", archive, *objects], check=True, env=dict(os.environ, ZERO_AR_DATE="1"))
    identity = json.loads((temp / "module/out/source-identity.json").read_text())
    report = dict(scope="host-only, no board owner or final link", target=TARGET, kernel=sha,
                  gts8wifi=GTS_REV, module=MODULE_REV, adapt=adapt_digest(), source_lock=identity["source_lock_sha256"],
                  sha256=hashlib.sha256(archive.read_bytes()).hexdigest(), objects=len(objects),
                  imports=sorted(needed), unresolved=[], collisions=[])
    result = temp / "ath11k.json"
    result.write_text(json.dumps(report, indent=2) + "\n")
    for file in (archive, result):
        file.replace(OUT / file.name)
    print(f"ath11k core: {len(objects)} objects, {len(needed)} imports, 0 unresolved, 0 collisions. Host only.")



def prepare_wlfw(mod: Path):
    """Expose a narrow service lookup inside the private, pinned QRTR unit."""
    source = mod / "src/nw_qrtr.c"
    require(source.resolve() == mod.resolve() / "src/nw_qrtr.c", "Expected private QRTR source")
    body = source.read_bytes()
    require(hashlib.sha256(body).hexdigest() ==
            "618f640b633b04a503c30ba1926e1c75714831dc8a8750a4eee9e49d6e497d37",
            "Review QRTR service cache before changing the Wi-Fi module revision")
    helper = ROOT / "board/gaokun3/native/GaokunWlfw.inc"
    with TemporaryDirectory(dir=source.parent) as scratch:
        staged = Path(scratch) / source.name
        staged.write_bytes(body + b"\n" + helper.read_bytes())
        staged.replace(source)


def prepare_mhi_reload(mod: Path):
    """Allow rearming the pre-image MMIO setup after a confirmed MHI reset."""
    source = mod / "src/nw_mhi.c"
    require(source.resolve() == mod.resolve() / "src/nw_mhi.c", "Expected private MHI source")
    body = source.read_bytes()
    require(hashlib.sha256(body).hexdigest() ==
            "dc26c79b4468789ce90dafa3698e1085271e7667f5abffde3136546864b2ced4",
            "Review pre-image setup before changing the Wi-Fi module revision")
    anchor = b"void nw_mhi_pre_load(struct mhi_controller *c) {"
    once = b"static int done; if (done) return; done = 1;"
    require(body.count(anchor) == body.count(once) == 1, "Unexpected MHI preload guard")
    body = body.replace(anchor, b"unsigned char nw_wifi_gaokun_preloaded;\n" + anchor)
    body = body.replace(once, b"if (nw_wifi_gaokun_preloaded) return; nw_wifi_gaokun_preloaded = 1;")
    with TemporaryDirectory(dir=source.parent) as scratch:
        staged = Path(scratch) / source.name
        staged.write_bytes(body)
        staged.replace(source)


def prepare_shadow_timer(mod: Path):
    """Backport gaokun3-dev/linux-patches wifi/0013 by Akisaira to Linux 7.0.14."""
    # Only replace the generated file. setup.py links it to the shared Linux cache.
    source = mod / "out/ath11k-src/dp.c"
    require(source.parent.resolve() == mod.resolve() / "out/ath11k-src",
            "Expected a private ath11k staging directory")
    body = source.read_bytes()
    require(hashlib.sha256(body).hexdigest() == DP_SHA256,
            "Review ath11k shadow timer stop semantics for this Linux revision")
    anchor = b"\ttimer_delete_sync(&update_timer->timer);\n"
    require(body.count(anchor) == 1, "Unexpected ath11k shadow timer cleanup")
    fixed = body.replace(anchor, anchor + b"\tupdate_timer->started = false;\n")
    with TemporaryDirectory(dir=source.parent) as scratch:
        copy = Path(scratch) / "dp.c"
        copy.write_bytes(fixed)
        copy.replace(source)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--fetch", action="store_true", help="only prepare the pinned source cache")
    args = ap.parse_args()
    OUT.mkdir(exist_ok=True, parents=True)
    lock = (OUT / "build.lock").open("a")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    with TemporaryDirectory(dir=OUT) as directory:
        temp = Path(directory)
        gts = temp / "gts"
        export(GTS, GTS_REV, gts, "drivers/Ath11kWifi", "scripts/build-gts8-wifi.py")
        overlay = gts / "drivers/Ath11kWifi"
        if MODULE.exists():
            require(output("git", "-C", MODULE, "rev-parse", "HEAD") == MODULE_REV and
                    not output("git", "-C", MODULE, "status", "--porcelain"), "Preserve modified source cache")
        if args.fetch:
            sp.run([sys.executable, "-B", overlay / "fetch.py", MODULE], check=True)
            return
        require(MODULE.is_dir(), "Run make ath11k-fetch first")
        mod = temp / "module"
        export(MODULE, MODULE_REV, mod)
        (mod / "deps").symlink_to(MODULE / "deps", target_is_directory=True)
        sp.run([sys.executable, "-B", "tools/fetch-sources.py", "--check"], cwd=mod, check=True)
        sp.run(["bash", "tools/prepare.sh"], cwd=mod, check=True)
        sp.run([sys.executable, "-B", overlay / "setup.py", mod, "--prepare"], check=True)
        adapt_core(mod)
        prepare_shadow_timer(mod)
        prepare_wlfw(mod)
        # Compile the worker observer in the same ABI as the pinned ath11k driver.
        state = ROOT / "board/gaokun3/native/GaokunAthState.c"
        with (mod / "src11/nw_wifi.c").open("a") as unit:
            if os.environ.get("GAOKUN_WLFW_RELOAD") == "1":
                prepare_mhi_reload(mod)
                unit.write("\n#define GAOKUN_WLFW_RELOAD 1\n")
            unit.write("\n" + state.read_text())
        recipe(gts, temp)
        check(temp)


if __name__ == "__main__":
    main()
