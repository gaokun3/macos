# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit & ASan/UBSan integration tests for Power P2-C (WCN6855 WMI STA BMPS)."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))

import device_package
from wifi.ath11k import (
    adapt_ath11k_ps,
    adapt_control_hdr_ps,
    adapt_control_ps,
    adapt_digest,
    adapt_mac80211_ps,
    adapt_mainline_ps,
)
from wifi.port import adapt_net, adapt_net_ps


class WifiBmpsTests(unittest.TestCase):
    def test_boot_arg_whitelist_and_zero_daily_delta(self):
        # gk-wifi-ps=0 (kill-switch) and gk-wifi-ps=1 are valid experiment tokens.
        opts_off = device_package.options("gk-wifi-ps=0")
        self.assertEqual(opts_off.get("gk-wifi-ps"), "0")
        opts_on = device_package.options("gk-wifi-ps=1")
        self.assertEqual(opts_on.get("gk-wifi-ps"), "1")
        with self.assertRaises(ValueError):
            device_package.options("gk-wifi-ps=2")

        # 0 B daily boot-args / GaokunProfile.def delta: BMPS is default-ON.
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertNotIn("gk-wifi-ps", daily)
        self.assertNotIn("gk-wifi-ps", profile)

    def test_adapt_digest_tracks_ps_adapters(self):
        digest = adapt_digest()
        self.assertEqual(len(digest), 64)
        self.assertTrue(all(c in "0123456789abcdef" for c in digest))

    def test_core_ps_adapters_compile_and_clamp_asan(self):
        hdr_stub = "int nw_cfg80211_set_power(int enabled);\n"
        hdr_out = adapt_control_hdr_ps(hdr_stub)
        self.assertIn("int nw_cfg80211_set_power_save(int enabled, int timeout_ms);", hdr_out)

        ctrl_stub = (
            "int nw_cfg80211_set_power(int enabled) {\n"
            "  int result = enabled ? dev_open(primary, NULL) : 0;\n"
            "  if (enabled) radio_enabled = result == 0;\n"
            "  rtnl_unlock(); return result;\n"
            "}\n"
        )
        ctrl_out = adapt_control_ps(ctrl_stub)
        ctrl_fn = ctrl_out[ctrl_out.index("int nw_cfg80211_set_power_save"):]
        self.assertIn("rtnl_lock();", ctrl_fn)
        self.assertIn("wiphy_lock(&rdev->wiphy);", ctrl_fn)
        self.assertIn("wdev->ps = want;", ctrl_fn)
        self.assertIn("wdev->ps_timeout = timeout_ms;", ctrl_fn)

        mac80211_stub = (
            "static int ieee80211_set_power_mgmt(struct wiphy *wiphy, struct net_device *dev,\n"
            "                                    bool enabled, int timeout)\n"
            "{\n"
            "\tstruct ieee80211_sub_if_data *sdata = IEEE80211_DEV_TO_SUB_IF(dev);\n"
            "\tstruct ieee80211_local *local = wdev_priv(dev->ieee80211_ptr);\n"
            "\tunsigned int link_id;\n"
            "\t(void)wiphy;\n"
            "\tif (enabled == sdata->u.mgd.powersave &&\n"
            "\t    timeout == local->dynamic_ps_forced_timeout)\n"
            "\t\treturn 0;\n"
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
            "\treturn 0;\n"
            "}\n"
        )
        mac80211_out = adapt_mac80211_ps(mac80211_stub)
        self.assertIn("local->hw.conf.dynamic_ps_timeout = timeout > 0 ? timeout : 0;", mac80211_out)
        self.assertIn("ieee80211_vif_cfg_change_notify(sdata, BSS_CHANGED_PS);", mac80211_out)

        ath11k_stub = (
            "static int ath11k_mac_vif_setup_ps(struct ath11k_vif *arvif)\n"
            "{\n"
            "\tstruct ath11k *ar = arvif->ar;\n"
            "\tstruct ieee80211_vif *vif = arvif->vif;\n"
            "\tstruct ieee80211_conf *conf = &ar->hw->conf;\n"
            "\tenum wmi_sta_powersave_param param;\n"
            "\tenum wmi_sta_ps_mode psmode;\n"
            "\tint ret;\n"
            "\tint timeout;\n"
            "\tbool enable_ps = arvif->ps;\n"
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
            "}\n"
        )
        ath11k_out = adapt_ath11k_ps(ath11k_stub)
        self.assertIn("if (timeout < 100)", ath11k_out)
        self.assertIn("nw_mainline_ps_applied(", ath11k_out)

        ml_stub = (
            "static struct { bool pending, enabled; unsigned revision; } radio;\n"
            "static void init_stub(void) {\n"
            "  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0;\n"
            "}\n"
            "void nw_wifi_power(int enabled) {\n"
            "  lx_shared_spin_lock(&boundary_lock); memzero_explicit(&ui, sizeof(ui));\n"
            "  radio.pending = true; radio.enabled = !!enabled; radio.revision++;\n"
            "  join_waiting = false;\n"
            "  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }\n"
            "  clear_connection(enabled ? NW_STA_IDLE : NW_STA_OFF); epoch++; lx_shared_spin_unlock(&boundary_lock);\n"
            "}\n"
            "static void run_stub(void) {\n"
            "  if (power_pending) {\n"
            "    if (!result) {\n"
            "      lx_shared_spin_lock(&boundary_lock); if (radio.revision == power_revision) radio.pending = false; lx_shared_spin_unlock(&boundary_lock);\n"
            "    }\n"
            "  }\n"
            "  struct ui_request pending;\n"
            "  (void)pending;\n"
            "}\n"
        )
        ml_out = adapt_mainline_ps(ml_stub)
        self.assertIn("ps_state.timeout_ms = 1500u;", ml_out)
        self.assertIn("u32 nw_wifi_ps_seq(void)", ml_out)
        self.assertIn("int nw_wifi_set_power_save(int enabled, int timeout_ms)", ml_out)
        self.assertIn("void nw_wifi_ps_status_get(struct nw_wifi_ps_status *out)", ml_out)
        self.assertIn("void nw_mainline_ps_applied(int enabled, unsigned timeout_ms, int err)", ml_out)
        self.assertIn("ps_err_before = ps_state.error_count;", ml_out)
        self.assertIn("if (ps_state.error_count == ps_err_before)", ml_out)

        harness = (
            "#include <assert.h>\n"
            "#include <errno.h>\n"
            "#include <stdbool.h>\n"
            "#include <stdint.h>\n"
            "#include <string.h>\n"
            "typedef uint8_t u8; typedef uint32_t u32; typedef int32_t s32;\n"
            "#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))\n"
            "#define SUPPORTS_DYNAMIC_PS 1\n"
            "#define IEEE80211_CONF_CHANGE_PS 1\n"
            "#define BSS_CHANGED_PS 1\n"
            "#define ATH11K_DBG_MAC 1\n"
            "#define NW_STA_OFF 0\n"
            "#define NW_STA_IDLE 1\n"
            "enum wmi_sta_powersave_param { WMI_STA_PS_PARAM_INACTIVITY_TIME = 3 };\n"
            "enum wmi_sta_ps_mode { WMI_STA_PS_MODE_DISABLED = 0, WMI_STA_PS_MODE_ENABLED = 1 };\n"
            "struct ieee80211_conf { int dynamic_ps_timeout; };\n"
            "struct ieee80211_hw { struct ieee80211_conf conf; };\n"
            "struct ieee80211_bss_conf { uint16_t beacon_int; };\n"
            "struct ieee80211_vif_cfg { bool ps; };\n"
            "struct ieee80211_vif { struct ieee80211_bss_conf bss_conf; struct ieee80211_vif_cfg cfg; };\n"
            "struct ath11k_base { int dummy; };\n"
            "struct ath11k { struct ath11k_base *ab; struct ieee80211_hw *hw; };\n"
            "struct ath11k_vif { struct ath11k *ar; struct ieee80211_vif *vif; int vdev_id; bool ps; };\n"
            "struct net_device;\n"
            "struct wiphy { int locked; };\n"
            "struct cfg80211_ops { int (*set_power_mgmt)(struct wiphy *, struct net_device *, bool, int); };\n"
            "struct cfg80211_registered_device { struct wiphy wiphy; const struct cfg80211_ops *ops; };\n"
            "struct wireless_dev { struct wiphy *wiphy; bool ps; int ps_timeout; };\n"
            "struct net_device { bool registered; bool running; struct wireless_dev *ieee80211_ptr; };\n"
            "struct ieee80211_link_data { struct { int req_smps; } u_mgd; };\n"
            "struct ieee80211_local { struct ieee80211_hw hw; int dynamic_ps_forced_timeout; };\n"
            "struct ieee80211_sub_if_data { struct ieee80211_vif vif; struct { struct { bool powersave; } mgd; } u; struct ieee80211_link_data *link[1]; };\n"
            "struct ui_request { int dummy; };\n"
            "#define sdata_dereference(p, s) (NULL)\n"
            "#define __ieee80211_request_smps_mgd(s, l, r) ((void)0)\n"
            "#define ath11k_warn(ab, ...) ((void)(ab))\n"
            "#define ath11k_dbg(ab, m, ...) ((void)(ab))\n"
            "static void lx_log(int lvl, const char *fmt, ...) { (void)lvl; (void)fmt; }\n"
            "#define memzero_explicit(p, n) memset((p), 0, (n))\n"
            "#define ieee80211_tu_to_usec(tu) ((unsigned)(tu) * 1024u)\n"
            "static int boundary_lock, g_rtnl, g_wiphy, g_wmi_param_calls, g_wmi_mode_calls, g_notify_calls;\n"
            "static int g_last_wmi_timeout = -1, g_last_wmi_mode = -1, g_fail_wmi_param = 0;\n"
            "static bool g_assoc_auth = false, stopping = false, scan_waiting = false, scan_ack_pending = false, join_waiting = false;\n"
            "static unsigned scan_deadline = 0, epoch = 0, power_revision = 0;\n"
            "static bool power_pending = false, power_enabled = true;\n"
            "static int result = 0;\n"
            "static struct ui_request ui;\n"
            "static struct net_device *primary = NULL;\n"
            "static struct ieee80211_sub_if_data g_sdata;\n"
            "static struct ieee80211_local g_local;\n"
            "static struct ath11k_base g_ab;\n"
            "static struct ath11k g_ar = { &g_ab, &g_local.hw };\n"
            "static struct ath11k_vif g_arvif = { &g_ar, &g_sdata.vif, 0, false };\n"
            "static struct cfg80211_registered_device g_rdev;\n"
            "static struct wireless_dev g_wdev;\n"
            "static struct net_device g_dev;\n"
            "static void lx_shared_spin_lock(int *l) { assert(*l == 0); *l = 1; }\n"
            "static void lx_shared_spin_unlock(int *l) { assert(*l == 1); *l = 0; }\n"
            "static void clear_connection(unsigned s) { (void)s; }\n"
            "static void rtnl_lock(void) { assert(g_rtnl == 0 && g_wiphy == 0); g_rtnl = 1; }\n"
            "static void rtnl_unlock(void) { assert(g_rtnl == 1 && g_wiphy == 0); g_rtnl = 0; }\n"
            "static void wiphy_lock(struct wiphy *w) { (void)w; assert(g_rtnl == 1 && g_wiphy == 0); g_wiphy = 1; }\n"
            "static void wiphy_unlock(struct wiphy *w) { (void)w; assert(g_rtnl == 1 && g_wiphy == 1); g_wiphy = 0; }\n"
            "static struct cfg80211_registered_device *wiphy_to_rdev(struct wiphy *w) { (void)w; return &g_rdev; }\n"
            "static bool netif_running(struct net_device *d) { return d && d->running; }\n"
            "static struct ieee80211_sub_if_data *IEEE80211_DEV_TO_SUB_IF(struct net_device *d) { (void)d; return &g_sdata; }\n"
            "static struct ieee80211_local *wdev_priv(struct wireless_dev *w) { (void)w; return &g_local; }\n"
            "static bool ieee80211_hw_check(struct ieee80211_hw *h, int f) { (void)h; (void)f; return true; }\n"
            "static void ieee80211_hw_config(struct ieee80211_local *l, int r, int c) { (void)l; (void)r; (void)c; }\n"
            "static void ieee80211_recalc_ps(struct ieee80211_local *l) { (void)l; }\n"
            "int nw_cfg80211_set_power_save(int enabled, int timeout_ms);\n"
            "void nw_mainline_ps_applied(int en, unsigned to, int err);\n"
            "static int ath11k_wmi_set_sta_ps_param(struct ath11k *ar, int vdev, int param, int val) {\n"
            "  (void)ar; (void)vdev; assert(param == WMI_STA_PS_PARAM_INACTIVITY_TIME);\n"
            "  assert(val >= 100 && val <= 10000); g_wmi_param_calls++; g_last_wmi_timeout = val;\n"
            "  return g_fail_wmi_param;\n"
            "}\n"
            "static int ath11k_wmi_pdev_set_ps_mode(struct ath11k *ar, int vdev, int mode) {\n"
            "  (void)ar; (void)vdev; g_wmi_mode_calls++; g_last_wmi_mode = mode; return 0;\n"
            "}\n"
            + ath11k_out
            + "static void ieee80211_vif_cfg_change_notify(struct ieee80211_sub_if_data *s, int ch) {\n"
            "  (void)ch; g_notify_calls++; g_arvif.ps = s->vif.cfg.ps; (void)ath11k_mac_vif_setup_ps(&g_arvif);\n"
            "}\n"
            "static void ieee80211_recalc_ps_vif(struct ieee80211_sub_if_data *s) {\n"
            "  bool allowed = s->u.mgd.powersave && g_assoc_auth;\n"
            "  if (s->vif.cfg.ps != allowed) { s->vif.cfg.ps = allowed; ieee80211_vif_cfg_change_notify(s, BSS_CHANGED_PS); }\n"
            "}\n"
            + mac80211_out
            + ctrl_fn
            + ml_out
            + "static const struct cfg80211_ops g_ops = { .set_power_mgmt = ieee80211_set_power_mgmt };\n"
            "int main(void) {\n"
            "  init_stub();\n"
            "  struct nw_wifi_ps_status st;\n"
            "  nw_wifi_ps_status_get(&st);\n"
            "  assert(st.want_timeout_ms == 1500 && nw_wifi_ps_seq() == 1u);\n"
            "  g_rdev.ops = &g_ops; g_wdev.wiphy = &g_rdev.wiphy; g_dev.ieee80211_ptr = &g_wdev;\n"
            "  g_local.dynamic_ps_forced_timeout = -1;\n"
            "  assert(nw_cfg80211_set_power_save(1, 0) == -ENODEV);\n"
            "  primary = &g_dev; g_dev.registered = true; g_dev.running = false;\n"
            "  /* Default opt-in OFF boot: nw_wifi_set_power_save(0, 1500) leaves hw=0, zero WMI calls before and after association */\n"
            "  u32 seq0 = nw_wifi_ps_seq();\n"
            "  assert(nw_wifi_set_power_save(0, 1500) == 0);\n"
            "  u32 seq_def_q = nw_wifi_ps_seq(); assert(seq_def_q > seq0);\n"
            "  run_stub();\n"
            "  u32 seq_def_done = nw_wifi_ps_seq(); assert(seq_def_done > seq_def_q);\n"
            "  assert(g_wdev.ps == false && g_wdev.ps_timeout == 1500 && g_wmi_mode_calls == 0 && g_wmi_param_calls == 0);\n"
            "  g_dev.running = true; g_assoc_auth = true;\n"
            "  ieee80211_recalc_ps_vif(&g_sdata);\n"
            "  assert(nw_wifi_set_power_save(0, 1500) == 0);\n"
            "  run_stub();\n"
            "  u32 seq_def_assoc = nw_wifi_ps_seq(); assert(seq_def_assoc > seq_def_done);\n"
            "  nw_wifi_ps_status_get(&st);\n"
            "  assert(st.want_enabled == 0 && st.hw_enabled == 0 && st.hw_timeout_ms == 0 && st.pending == 0);\n"
            "  assert(g_wdev.ps == false && g_wmi_mode_calls == 0 && g_wmi_param_calls == 0 && g_notify_calls == 0);\n"
            "  g_dev.running = false; g_assoc_auth = false;\n"
            "  /* Interface down with opt-in: stores clamped 100 ms on wdev without firing WMI */\n"
            "  assert(nw_wifi_set_power_save(1, 0) == 0);\n"
            "  u32 seq1 = nw_wifi_ps_seq(); assert(seq1 > seq_def_assoc);\n"
            "  run_stub();\n"
            "  u32 seq2 = nw_wifi_ps_seq(); assert(seq2 > seq1);\n"
            "  assert(g_wdev.ps == true && g_wdev.ps_timeout == 100 && g_wmi_mode_calls == 0);\n"
            "  /* Idle step with no pending work MUST NOT advance ps_change_seq */\n"
            "  run_stub();\n"
            "  assert(nw_wifi_ps_seq() == seq2);\n"
            "  /* Interface up + associated/authorized: enables WMI_STA_PS_MODE_ENABLED with >=100 ms */\n"
            "  g_dev.running = true; g_assoc_auth = true; g_sdata.vif.bss_conf.beacon_int = 0;\n"
            "  assert(nw_wifi_set_power_save(1, 50) == 0);\n"
            "  u32 seq_q = nw_wifi_ps_seq(); assert(seq_q > seq2);\n"
            "  run_stub();\n"
            "  u32 seq_done = nw_wifi_ps_seq(); assert(seq_done > seq_q);\n"
            "  nw_wifi_ps_status_get(&st);\n"
            "  assert(g_last_wmi_timeout == 100 && g_last_wmi_mode == WMI_STA_PS_MODE_ENABLED);\n"
            "  assert(st.hw_enabled == 1 && st.hw_timeout_ms == 100 && st.pending == 0 && st.error_count == 0 && st.last_err == 0);\n"
            "  assert(g_notify_calls == 1);\n"
            "  /* 100 -> 200 ms: async apply advances seq and clears pend=0 without a second write */\n"
            "  assert(nw_wifi_set_power_save(1, 200) == 0);\n"
            "  u32 seq_200_q = nw_wifi_ps_seq(); assert(seq_200_q > seq_done);\n"
            "  nw_wifi_ps_status_get(&st); assert(st.pending == 1 && st.hw_timeout_ms == 100);\n"
            "  run_stub();\n"
            "  u32 seq_200_done = nw_wifi_ps_seq(); assert(seq_200_done > seq_200_q);\n"
            "  nw_wifi_ps_status_get(&st); assert(st.pending == 0 && st.hw_timeout_ms == 200 && st.last_err == 0);\n"
            "  /* Audit regression test: void bss_info_changed WMI error MUST NOT be clobbered to 0! */\n"
            "  g_fail_wmi_param = -ETIMEDOUT;\n"
            "  assert(nw_wifi_set_power_save(1, 250) == 0);\n"
            "  run_stub();\n"
            "  nw_wifi_ps_status_get(&st);\n"
            "  assert(st.pending == 0 && st.error_count == 1 && st.last_err == -ETIMEDOUT);\n"
            "  assert(g_notify_calls == 3);\n"
            "  /* Subsequent clean timeout update clears last_err back to 0 */\n"
            "  g_fail_wmi_param = 0;\n"
            "  assert(nw_wifi_set_power_save(1, 300) == 0);\n"
            "  run_stub();\n"
            "  nw_wifi_ps_status_get(&st);\n"
            "  assert(g_last_wmi_timeout == 300 && st.hw_timeout_ms == 300 && st.error_count == 1 && st.last_err == 0);\n"
            "  /* Disable BMPS sends WMI_STA_PS_MODE_DISABLED and advances seq for convergence */\n"
            "  assert(nw_wifi_set_power_save(0, 300) == 0);\n"
            "  u32 seq_off_q = nw_wifi_ps_seq();\n"
            "  run_stub();\n"
            "  assert(nw_wifi_ps_seq() > seq_off_q);\n"
            "  nw_wifi_ps_status_get(&st);\n"
            "  assert(g_last_wmi_mode == WMI_STA_PS_MODE_DISABLED && st.hw_enabled == 0 && st.hw_timeout_ms == 0 && st.pending == 0 && g_wdev.ps == false);\n"
            "  /* Direct ath11k zero-timeout + zero-beacon fallback still strictly clamps to 100 ms */\n"
            "  g_local.hw.conf.dynamic_ps_timeout = 0; g_sdata.vif.bss_conf.beacon_int = 0; g_arvif.ps = true;\n"
            "  assert(ath11k_mac_vif_setup_ps(&g_arvif) == 0 && g_last_wmi_timeout == 100);\n"
            "  assert(g_wmi_param_calls == 5);\n"
            "  (void)scan_ack_pending; (void)join_waiting; (void)scan_deadline; (void)epoch;\n"
            "  return 0;\n"
            "}\n"
        )
        with TemporaryDirectory() as tmp:
            exe = Path(tmp) / "bmps_core_test"
            subprocess.run(
                [
                    "clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-x", "c", "-", "-o", str(exe),
                ],
                input=harness,
                text=True,
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_adapt_net_ps_anchors_and_markers(self):
        stub = (
            '#include "WifiScanPolicy.h"\n'
            'enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10 };\n'
            'unsigned gScanCursor, gScanning;\n'
            'void on_scan_done() { __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE); gScanCursor = 0; post_event(kEvScanDone, nullptr, 0); }\n'
            '  if (code != kEvScanDone || error) log(6, "wifi-net: event %u bytes %u -> %d", code, static_cast<unsigned>(length), error);\n'
            '  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);\n'
            '  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload\n'
            '    case kPower: { uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT; '
            'gUserJoin = true; gPower = in[2] != 0; log(6, "wifi-net: power set %u", in[2]); '
            'if (!gPower) disconnect_user(); nw_wifi_power(gPower); sheng_wifi_wake(); '
            'post_event(kEvPowerChanged, nullptr, 0); return 0; }\n'
            '      if (scanType == kScanTypeCached && nw_wifi_bss_count() > 0) { gScanCursor = 0; gResultsShown = 24; return 0; }\n'
            '        gScanning = 1; gScanCursor = 0;\n'
            '      gScanning = 1; gScanCursor = 0;\n'
            '    case kScanCacheClear: case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: return 0;\n'
            '  case kPowerSave: return answer_value(rq, 0);\n'
            '  case kPhyMode: w[0] = 1; w[1] = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40; w[2] = st.state == NW_STA_UP ? 0x8 : 0; return copy_out(rq, w, 12);\n'
            '  case kScanResult: {\n'
            '    // A held network that has not been heard for a minute is passed over (WifiScanPolicy.h).\n'
            '    nw_bss_info b; const int count = nw_wifi_bss_count();\n'
            '    do {\n'
            '      if (gScanCursor >= static_cast<unsigned>(count) || nw_wifi_bss_get(static_cast<int>(gScanCursor), &b)) { gScanCursor = 0; return EIO; }   // after the last record\n'
            '      gScanCursor++;\n'
            '    } while (sheng_wifi_held_stale(b.age_ms));\n'
            '    fill_result(out.res, b, rq.req_len);\n'
            '    if (gResultsShown < 24) { ++gResultsShown; log(6, "wifi-net: scan result %u: %u MHz, %d dBm, name of %u bytes", gScanCursor, b.freq_mhz, b.signal_dbm, b.ssid_len); }\n'
            '    return copy_out(rq, &out.res, sizeof out.res); }\n'
            '  gGrp = lck_grp_alloc_init("wifi-net", LCK_GRP_ATTR_NULL); gLock = lck_mtx_alloc_init(gGrp, LCK_ATTR_NULL);\n'
            '  bool attached = false;\n'
            '  for (unsigned waited = 0; !(attached = sheng_ethernet_wifi_attach(ethernet_output, request, kernelRequest)) && waited < 30000; waited += 100) IOSleep(100);\n'
            '  if (!attached) { log(3, "wifi-net: no Ethernet controller (ethernet=1) to carry the module\'s frames"); return; }\n'
            '  gIf = sheng_ethernet_ifnet();\n'
            'void post_link(bool up) {\n'
            '  gLinkUpMs = up ? continuous_ms() : 0;\n'
            '  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface\'s flags\n'
            '}\n'
            'void on_connect_done(int result) {\n'
            '  if (result == NW_RES_OK) {\n'
            '    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = st.signal_dbm > -95 ? st.signal_dbm + 95 : 0;\n'
            '    post_event(kEvLinkChanged, &ev, sizeof ev);\n'
            '  }\n'
            '}\n'
            'void on_link_lost(int reason) {\n'
            '  log(6, "wifi-net: link lost: reason %d", reason);\n'
            '  gAssocResult = kAssocFailed;\n'
            '  post_link_down(true, reason);\n'
            '}\n'
            '  link_event event{}; event.rssi = status->signal_dbm;\n'
            '  event.noise = static_cast<uint16_t>(-95); event.snr = status->signal_dbm > -95 ? status->signal_dbm + 95 : 0;\n'
            '  post_event(kEvLinkChanged, &event, sizeof event);\n'
        )
        out = adapt_net_ps(adapt_net(stub))
        for token in (
            '#include "GaokunWifiPs.h"',
            'uint32_t psArg = 0;',
            'PE_parse_boot_argn("gk-wifi-ps"',
            'gaokun_wifi_ps::decodeApple80211Mode',
            'gPsPolicy.effectiveAppleMode()',
            'nw_wifi_set_power_save(',
            'nw_wifi_ps_status_get(',
            'nw_wifi_ps_seq()',
            'gaokun_wifi_ps::PropertySync gPsPropSync{};',
            'extern "C" void gaokun_wifi_ps_sync_property(void)',
            'plat->setProperty("GaokunWifiPs"',
            'gaokun_wifi_ps_sysctl',
            'gaokun_wifi_ps_enable_sysctl',
            'gaokun_wifi_ps_timeout_sysctl',
        ):
            self.assertIn(token, out)
        self.assertNotIn("case kPowerSave: return answer_value(rq, 0);", out)
        # Single-publisher invariant: GaokunWifiPs setProperty only appears once
        # (inside worker-thread gaokun_wifi_ps_sync_property), never in sysctl/ioctl threads.
        self.assertEqual(out.count('plat->setProperty("GaokunWifiPs"'), 1)
        self.assertIn('extern "C" void gaokun_wifi_ps_sync_property(void);',
                      (ROOT / "board/gaokun3/native/GaokunAthWorker.inc").read_text())
        self.assertIn('if (net) gaokun_wifi_ps_sync_property();',
                      (ROOT / "board/gaokun3/native/GaokunAthRun.inc").read_text())

    def test_strict_exclusions_no_pcie4_aspm_or_daily_args_growth(self):
        # Strictly zero PCIe4 ASPM/L1SS touches and zero daily boot-args growth.
        tracked = subprocess.check_output(
            ["git", "-C", str(ROOT), "status", "--porcelain"], text=True
        ).splitlines()
        changed = {line[3:].strip() for line in tracked if len(line) > 3}
        forbidden = {
            "board/gaokun3/native/GaokunWifiMsi.h",
            "board/gaokun3/native/GaokunWifiProbe.cpp",
            "board/gaokun3/native/GaokunWifiProbe.h",
            "board/gaokun3/native/GaokunBacklightSysctl.c",
            "board/gaokun3/configs/rework-daily.args",
            "board/gaokun3/native/GaokunProfile.def",
        }
        self.assertEqual(changed & forbidden, set())
        for rel in (
            "board/gaokun3/native/GaokunWifiPs.h",
            "tools/_lib/wifi/ath11k.py",
            "tools/_lib/wifi/port.py",
        ):
            text = (ROOT / rel).read_text()
            for banned in ("PARF_PM_CTRL", "ASPM", "L1SS", "0x001E"):
                self.assertNotIn(banned, text, f"{banned} must not appear in {rel}")

    def test_device_install_validates_wifi_ps_markers(self):
        install_text = (ROOT / "tools/_lib/device_install.py").read_text()
        self.assertIn("WIFI_PS", install_text)
        self.assertIn('b"gk-wifi-ps\\0"', install_text)
        self.assertIn('b"GaokunWifiPs\\0"', install_text)


if __name__ == "__main__":
    unittest.main()
