#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the XNU Wi-Fi boot gate and directory preparation on the host."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
from wifi.ath11k import adapt_control, adapt_mainline, adapt_netdev
from wifi.port import adapt_net, adapt_producers


class WifiService(unittest.TestCase):
    def test_producer_sites(self):
        sites = ("errno_t if_output(ifnet_t, mbuf_t m) {",
                 "int apple80211(bool set, apple80211req &rq) {",
                 "    if (found) { gKeyed = hasPsk;")
        src = "\n".join(sites)
        self.assertEqual(adapt_producers(src).count("GaokunWifiDrain::Producer"), 3)
        for site in sites:
            for invalid in (src + site, src.replace(site, "")):
                with self.assertRaises(SystemExit):
                    adapt_producers(invalid)

    def test_wifi_without_keyboard(self):
        patch = (ROOT / "board/gaokun3/patches/xnu/wifi-service.patch").read_text()
        body = "\n".join(row[1:] for row in patch.splitlines()
                         if row.startswith("+") and not row.startswith("+++"))
        gate = body[body.index("unsigned gk_radio = 0;"):]
        dirs = body[body.index("for (unsigned i = 0; i < 3; i++)"):
                    body.index("for (unsigned i = 0; i < 4; i++)")]
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#define printf(...) ((void)0)
static int result, radio, calls;
#define gaokun_wifi_service_result result
#define gaokun_wifi_prepare(...) (++calls, 0)
#define PE_parse_boot_argn(key, out, n) (assert(!strcmp(key,"gaokun-wifi")), *(out)=radio, radio!=0)
static void prepare(int error, int osk_mode, int gaokun_osk_result) {
    (void)osk_mode; (void)gaokun_osk_result;
    calls=0; result=ENXIO;
    @GATE@
}
static int missing, creates, denial, raced;
static int check_dir(int dir) {
    return dir==missing ? (denial ? EPERM : ENOENT) : 0;
}
struct mkdir_args {char *path; int mode;};
static int create(struct mkdir_args *args) {
    assert(!strcmp(args->path,"/Library/Gaokun3") && args->mode==0755);
    ++creates; missing=-1;
    return raced ? EEXIST : 0;
}
#define mkdir(p,a,r) ((void)(r),create(a))
#define gaokun_osk_check(path,...) check_dir(i)
#define copyout(src,dst,len) (memcpy(dst,src,len),0)
static int dirs_check(void) {
    int error;
    char name[80];
    const char *dirs[]={"/Library","/Library/Gaokun3","/Library/LaunchDaemons"};
    @DIRS@
    return 0;
}
int main(void) {
    for (int osk=0;osk<=2;++osk) for (int status=-1;status<=1;++status) {
        radio=5;prepare(0,osk,status);assert(result==0 && calls==1);
        prepare(EIO,osk,status);assert(result==ENXIO && !calls);
        radio=4;prepare(0,osk,status);assert(result==ENXIO && !calls);
        radio=0;prepare(0,osk,status);assert(result==ENXIO && !calls);
    }
    missing=-1;assert(!dirs_check() && !creates);
    missing=0;assert(dirs_check()==ENOENT && !creates);
    missing=2;assert(dirs_check()==ENOENT && !creates);
    missing=1;denial=1;assert(dirs_check()==EPERM && !creates);
    denial=0;assert(!dirs_check() && creates==1);
    missing=1;raced=1;assert(!dirs_check() && creates==2);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "gate"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c", "-", "-o", exe], text=True, check=True,
                           input=harness.replace("@DIRS@", dirs).replace("@GATE@", gate))
            subprocess.run([exe], check=True)

    def test_wifi_power_scan_phy_and_handover(self):
        stub = (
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
            '  bool attached = false;\n'
            '  for (unsigned waited = 0; !(attached = sheng_ethernet_wifi_attach(ethernet_output, request, kernelRequest)) && waited < 30000; waited += 100) IOSleep(100);\n'
            '  if (!attached) { log(3, "wifi-net: no Ethernet controller (ethernet=1) to carry the module\'s frames"); return; }\n'
            '  gIf = sheng_ethernet_ifnet();\n'
            'void post_link(bool up) {\n'
            '  gLinkUpMs = up ? continuous_ms() : 0;\n'
            '  sheng_ethernet_wifi_link(up);   // the family posts the link events and sets the interface\'s flags\n'
            '}\n'
            '    link_event ev; memset(&ev, 0, sizeof ev); ev.rssi = st.signal_dbm; ev.noise = static_cast<uint16_t>(-95); ev.snr = st.signal_dbm > -95 ? st.signal_dbm + 95 : 0;\n'
            '    post_event(kEvLinkChanged, &ev, sizeof ev);\n'
            '  link_event event{}; event.rssi = status->signal_dbm;\n'
            '  event.noise = static_cast<uint16_t>(-95); event.snr = status->signal_dbm > -95 ? status->signal_dbm + 95 : 0;\n'
            '  post_event(kEvLinkChanged, &event, sizeof event);\n'
        )
        adapted = adapt_net(stub)
        self.assertIn('kEvScanCacheUpdated = 15', adapted)
        self.assertIn('code != kEvScanDone && code != kEvScanCacheUpdated', adapted)
        self.assertIn('gaokun_wifi_consume_preready_power', adapted)
        self.assertIn('ifnet_set_link_quality(gIf, q)', adapted)
        self.assertEqual(adapted.count('update_link_quality(true, '), 2)
        tap_pos = adapted.index('bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);')
        adj_pos = adapted.index('mbuf_adj(m, 14);')
        self.assertLess(tap_pos, adj_pos)

        cursor_decl = adapted[adapted.index('unsigned gScanCursor'):adapted.index('void on_scan_done')]
        on_scan_done = adapted[adapted.index('void on_scan_done'):adapted.index('  if ((code !=')]
        case_body = adapted[adapted.index('    case kPower: {'):adapted.index('      if (scanType ==')]
        clear_body = adapted[adapted.index('    case kScanCacheClear:'):adapted.index('  case kPhyMode: {')]
        phy_body = adapted[adapted.index('  case kPhyMode: {'):adapted.index('  case kScanResult: {')]
        scan_body = adapted[adapted.index('  case kScanResult: {'):adapted.index('  auto applyPreReadyPower')]
        attach_body = adapted[adapted.index('  auto applyPreReadyPower'):adapted.index('int gLastLinkQuality')]
        lqm_body = adapted[adapted.index('int gLastLinkQuality'):adapted.index('    link_event ev;')]

        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
enum {
    kPower = 1, kPhyMode = 14, kScanResult = 11, kScanCacheClear = 90,
    kLocale = 28, kCountryCode = 51, kPowerSave = 5, kAuthType = 2, kCipherKey = 3,
    kEvPowerChanged = 1, kEvScanDone = 10, kEvScanCacheUpdated = 15
};
enum { NW_STA_OFF = 0, NW_STA_IDLE = 1, NW_STA_SCAN = 2, NW_STA_UP = 5 };
struct nw_wifi_status { uint32_t state; uint8_t bssid[6]; uint32_t freq_mhz; };
struct nw_bss_info { uint8_t bssid[6]; uint32_t freq_mhz; int8_t signal_dbm; uint8_t ssid_len; uint32_t age_ms; uint16_t ie_len; uint8_t ie[384]; };
struct apple80211req { uint32_t val; bool fail; uint32_t req_len; };
struct scan_result { uint32_t freq_mhz; };
struct Out { scan_result res; };

static bool gUserJoin = false, gPower = true;
static uint32_t gRawState = NW_STA_UP;
static int gDisconnects = 0, gPowerCalls = 0, gLastPowerArg = -1, gWakes = 0;
static int gEvents = 0, gLastEvent = 0, gScanCacheEvents = 0, gScanDoneEvents = 0;
static nw_bss_info gBss[8]{};
static int gBssCount = 0;
static int gFailBssIndex = -1;
static bool gFailCopyOut = false;
static uint32_t gCopyOutWords[4]{};
static unsigned gResultsShown = 0;
static int gPreReadyConsumeQueue[4] = {-1, -1, -1, -1};
static int gPreReadyConsumeIdx = 0;
static int gLock = 0, gIf = 0;
static int ethernet_output = 0, request = 0, kernelRequest = 0;
static uint64_t gLinkUpMs = 0;
static int gLqmCalls = 0, gLastLqmSet = -999;
static uint64_t continuous_ms() { return 1234; }
static void sheng_ethernet_wifi_link(bool) {}
static int ifnet_set_link_quality(int ifp, int q) {
    if (!ifp) return EINVAL;
    ++gLqmCalls;
    gLastLqmSet = q;
    return 0;
}

static void post_event(int ev, const void *, size_t) {
    gLastEvent = ev;
    ++gEvents;
    if (ev == kEvScanCacheUpdated) ++gScanCacheEvents;
    if (ev == kEvScanDone) ++gScanDoneEvents;
}
@CURSOR_DECL@
@ON_SCAN_DONE@

extern "C" int gaokun_wifi_consume_preready_power(void) {
    if (gPreReadyConsumeIdx >= 4) return -1;
    return gPreReadyConsumeQueue[gPreReadyConsumeIdx++];
}
static int copy_in(apple80211req &rq, uint32_t *in, size_t n) {
    if (rq.fail) return EFAULT;
    memset(in, 0, n);
    in[2] = rq.val;
    return 0;
}
static int copy_out(apple80211req &, const void *src, size_t n) {
    if (gFailCopyOut) return EFAULT;
    if (n == 12) memcpy(gCopyOutWords, src, n);
    return 0;
}
static void log(int, const char *, ...) {}
static void nw_wifi_status_get(nw_wifi_status *out) { out->state = gRawState; }
static int nw_wifi_bss_count() { return gBssCount; }
static int nw_wifi_bss_get(int i, nw_bss_info *out) {
    if (i < 0 || i >= gBssCount || i == gFailBssIndex) return ENOENT;
    *out = gBss[i];
    return 0;
}
static bool sheng_wifi_held_stale(uint32_t age_ms) { return age_ms > 60000u; }
static void fill_result(scan_result &r, const nw_bss_info &b, uint32_t) { r.freq_mhz = b.freq_mhz; }
static void disconnect_user() { ++gDisconnects; }
static void nw_wifi_power(bool on) { ++gPowerCalls; gLastPowerArg = on ? 1 : 0; gRawState = on ? NW_STA_IDLE : NW_STA_OFF; }
static void sheng_wifi_wake() { ++gWakes; }
static bool sheng_ethernet_wifi_attach(int, int, int);
static int sheng_ethernet_ifnet() { return 1; }
static void IOSleep(int) {}
static int gLockDepth = 0, gLockAcquires = 0;
static void (*gDuringAttachHook)() = nullptr;
static void lck_mtx_lock(int &) { assert(gLockDepth == 0); ++gLockDepth; ++gLockAcquires; }
static void lck_mtx_unlock(int &) { assert(gLockDepth == 1); --gLockDepth; }
static bool sheng_ethernet_wifi_attach(int, int, int) {
    assert(gLockDepth == 0);
    if (gDuringAttachHook) gDuringAttachHook();
    return true;
}

static int handle_power(apple80211req &rq) {
    switch (kPower) {
@CASE@
    }
    return EINVAL;
}
static int handle_clear() {
    switch (kScanCacheClear) {
@CLEAR@
    }
    return EINVAL;
}
static int handle_phy(const nw_wifi_status &st, apple80211req &rq) {
    uint32_t w[4]{};
    switch (kPhyMode) {
@PHY@
    }
    return EINVAL;
}
static int handle_scan_step(apple80211req &rq) {
    Out out{};
    switch (kScanResult) {
@SCAN@
    }
    return EINVAL;
}
static void run_attach_handover() {
@ATTACH@
}
@LQM@
static void reset_counts() {
    gDisconnects = gPowerCalls = gWakes = gEvents = gLastEvent = gScanCacheEvents = gScanDoneEvents = 0;
    gLockAcquires = 0;
    gLastPowerArg = -1;
    gDuringAttachHook = nullptr;
}
int main() {
    // 1. Power idempotency checks.
    gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_UP; reset_counts();
    apple80211req r1{1, false, 24};
    assert(handle_power(r1) == 0 && gUserJoin && gLivePowerSet && gPower && gRawState == NW_STA_UP);
    assert(gPowerCalls == 0 && gDisconnects == 0 && gWakes == 0 && gEvents == 1 && gLastEvent == kEvPowerChanged);

    gPower = true; gRawState = NW_STA_OFF; reset_counts();
    apple80211req r3{1, false, 24};
    assert(handle_power(r3) == 0 && gPower && gRawState == NW_STA_IDLE && gPowerCalls == 1 && gLastPowerArg == 1);

    gPower = true; gRawState = NW_STA_UP; reset_counts();
    apple80211req r4{0, false, 24};
    assert(handle_power(r4) == 0 && !gPower && gRawState == NW_STA_OFF && gDisconnects == 1 && gPowerCalls == 1 && gLastPowerArg == 0);

    apple80211req r6{0, true, 24};
    reset_counts();
    assert(handle_power(r6) == EFAULT && gPowerCalls == 0 && gEvents == 0);

    // 2. Full kScanResult walk: aged-only BSS (>60,000 ms) returns 0 records and posts 0 events.
    apple80211req scanRq{0, false, sizeof(scan_result)};
    reset_counts(); gScanCursor = 0; gScanDelivered = false; gScanCacheGen = 1; gScanNotifiedGen = 0;
    gFailBssIndex = -1; gFailCopyOut = false;
    gBssCount = 1; gBss[0] = {}; gBss[0].age_ms = 60001u;
    assert(handle_scan_step(scanRq) == EIO);
    assert(gScanCursor == 0 && gScanCacheEvents == 0);

    // 3. Full kScanResult walk: reading the same unchanged cache 3 times posts event 15 only ONCE.
    reset_counts(); gBssCount = 2;
    gBss[0] = {}; gBss[0].freq_mhz = 5745; gBss[0].age_ms = 1000u;
    gBss[1] = {}; gBss[1].freq_mhz = 5180; gBss[1].age_ms = 2000u;
    for (int walk = 0; walk < 3; ++walk) {
        assert(handle_scan_step(scanRq) == 0);
        assert(handle_scan_step(scanRq) == 0);
        assert(handle_scan_step(scanRq) == EIO);
    }
    assert(gScanCacheEvents == 1);

    // 4. New scan completion (on_scan_done) advances generation -> next full walk posts 1 new event.
    on_scan_done();
    assert(gScanDoneEvents == 1);
    assert(handle_scan_step(scanRq) == 0);
    assert(handle_scan_step(scanRq) == 0);
    assert(handle_scan_step(scanRq) == EIO);
    assert(gScanCacheEvents == 2);

    // 5. Failed second BSS lookup mid-walk posts 0 events even after first record succeeded.
    on_scan_done();
    reset_counts();
    gFailBssIndex = 1;
    assert(handle_scan_step(scanRq) == 0);   // index 0 delivered
    assert(handle_scan_step(scanRq) == EIO); // index 1 lookup failure -> NO event 15!
    assert(gScanCursor == 0 && !gScanDelivered && gScanCacheEvents == 0);
    gFailBssIndex = -1;

    // 6. copy_out failure does not mark delivered and posts 0 events.
    on_scan_done();
    reset_counts();
    gBssCount = 1; gFailCopyOut = true;
    assert(handle_scan_step(scanRq) == EFAULT);
    gFailCopyOut = false;
    assert(handle_scan_step(scanRq) == EIO);
    assert(gScanCacheEvents == 0);

    // 7. kScanCacheClear resets cursor/delivery and marks current generation notified.
    on_scan_done();
    reset_counts();
    assert(handle_clear() == 0);
    assert(handle_scan_step(scanRq) == 0);
    assert(handle_scan_step(scanRq) == EIO);
    assert(gScanCacheEvents == 0);

    // 8. kPhyMode strict IE capability length validation matching nw_sta.c (HT>=26, 5GHz VHT>=12+HT, no HE overclaim).
    apple80211req dummy{};
    nw_wifi_status st{};
    const uint8_t bssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    memcpy(st.bssid, bssid, 6);
    gBss[0] = {}; memcpy(gBss[0].bssid, bssid, 6);
    constexpr uint32_t kSup = 0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x80u;

    st.state = NW_STA_IDLE; st.freq_mhz = 5745; gBssCount = 0;
    assert(handle_phy(st, dummy) == 0 && gCopyOutWords[0] == 1 && gCopyOutWords[1] == kSup && gCopyOutWords[2] == 0);

    st.state = NW_STA_UP; gBssCount = 1;

    // Empty HT (45,0), empty VHT (191,0), extension-only HE (255,1,35) MUST NOT report n/ac/ax!
    const uint8_t emptyIes[] = {45, 0, 191, 0, 255, 1, 35};
    memcpy(gBss[0].ie, emptyIes, sizeof emptyIes); gBss[0].ie_len = sizeof emptyIes;
    st.freq_mhz = 5745;
    assert(handle_phy(st, dummy) == 0 && gCopyOutWords[2] == 0x2u);
    st.freq_mhz = 2437;
    assert(handle_phy(st, dummy) == 0 && gCopyOutWords[2] == 0x8u);

    // Short HT (len=25) + short VHT (len=11) MUST NOT report n/ac!
    uint8_t shortIes[2 + 25 + 2 + 11]{};
    shortIes[0] = 45; shortIes[1] = 25;
    shortIes[27] = 191; shortIes[28] = 11;
    memcpy(gBss[0].ie, shortIes, sizeof shortIes); gBss[0].ie_len = sizeof shortIes;
    st.freq_mhz = 5745;
    assert(handle_phy(st, dummy) == 0 && gCopyOutWords[2] == 0x2u);

    // Full 26-byte HT on 2.4 GHz -> 802.11n (0x10); VHT on 2.4 GHz ignored.
    uint8_t htVhtIes[2 + 26 + 2 + 12 + 2 + 22]{};
    htVhtIes[0] = 45; htVhtIes[1] = 26;
    htVhtIes[28] = 191; htVhtIes[29] = 12;
    htVhtIes[42] = 255; htVhtIes[43] = 22; htVhtIes[44] = 35; // AP HE cap present
    memcpy(gBss[0].ie, htVhtIes, sizeof htVhtIes); gBss[0].ie_len = sizeof htVhtIes;
    st.freq_mhz = 2437;
    assert(handle_phy(st, dummy) == 0 && gCopyOutWords[2] == 0x10u);
    // On 5 GHz with valid HT(26) + VHT(12) + AP HE(22): reports negotiated 802.11ac (0x80), never overclaims 11ax.
    st.freq_mhz = 5745;
    assert(handle_phy(st, dummy) == 0 && gCopyOutWords[2] == 0x80u);

    // Valid VHT(12) WITHOUT valid HT(26) falls back to 11a (matches nw_sta.c line 285).
    uint8_t vhtOnly[2 + 12]{};
    vhtOnly[0] = 191; vhtOnly[1] = 12;
    memcpy(gBss[0].ie, vhtOnly, sizeof vhtOnly); gBss[0].ie_len = sizeof vhtOnly;
    st.freq_mhz = 5745;
    assert(handle_phy(st, dummy) == 0 && gCopyOutWords[2] == 0x2u);

    // 9. Deferred pre-ready power handover at attach (both directions + gLock serialization):
    // 9a. Pre-ready power-off only -> applies gPower=false before auto-join.
    reset_counts(); gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_IDLE;
    gPreReadyConsumeIdx = 0; gPreReadyConsumeQueue[0] = 0; gPreReadyConsumeQueue[1] = -1;
    run_attach_handover();
    assert(gIf == 1 && !gPower && gUserJoin && gPowerCalls == 1 && gLastPowerArg == 0 && gWakes == 1 && gRawState == NW_STA_OFF && gLockDepth == 0 && gLockAcquires == 2);

    // 9b. ON -> OFF during attach loop applies power-off once without cycling initial ON radio.
    reset_counts(); gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_IDLE;
    gPreReadyConsumeIdx = 0; gPreReadyConsumeQueue[0] = 1; gPreReadyConsumeQueue[1] = 0;
    run_attach_handover();
    assert(!gPower && gUserJoin && gPowerCalls == 1 && gLastPowerArg == 0 && gRawState == NW_STA_OFF && gLockDepth == 0);

    // 9c. OFF -> ON during attach loop restores radio back ON (reversing queued requests).
    reset_counts(); gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_IDLE;
    gPreReadyConsumeIdx = 0; gPreReadyConsumeQueue[0] = 0; gPreReadyConsumeQueue[1] = 1;
    run_attach_handover();
    assert(gPreReadyConsumeIdx == 2 && !gLivePowerSet && gPower && gUserJoin &&
           gPowerCalls == 2 && gLastPowerArg == 1 && gWakes == 2 && gRawState == NW_STA_IDLE && gLockDepth == 0);

    // 9d. ON -> ON on already-on radio never cycles nw_wifi_power().
    reset_counts(); gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_IDLE;
    gPreReadyConsumeIdx = 0; gPreReadyConsumeQueue[0] = 1; gPreReadyConsumeQueue[1] = 1;
    run_attach_handover();
    assert(gPower && gPowerCalls == 0 && gRawState == NW_STA_IDLE && gLockDepth == 0);

    // 9e. OFF -> OFF never double-toggles an already-off radio.
    reset_counts(); gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_IDLE;
    gPreReadyConsumeIdx = 0; gPreReadyConsumeQueue[0] = 0; gPreReadyConsumeQueue[1] = 0;
    run_attach_handover();
    assert(!gPower && gPowerCalls == 1 && gLastPowerArg == 0 && gRawState == NW_STA_OFF && gLockDepth == 0);

    // 9f. Live kPower SET(1) during attachment takes gLock and wins over a stale queued pre-ready OFF.
    reset_counts(); gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_IDLE;
    gPreReadyConsumeIdx = 0; gPreReadyConsumeQueue[0] = 0; gPreReadyConsumeQueue[1] = 0;
    gDuringAttachHook = []() {
        apple80211req onRq{1, false, 24};
        assert(handle_power(onRq) == 0);
    };
    run_attach_handover();
    assert(gLivePowerSet && gPower && gLastPowerArg == 1 && gPowerCalls == 2 && gRawState == NW_STA_IDLE &&
           gPreReadyConsumeIdx == 2 && gLockDepth == 0 && gLockAcquires == 3);

    // 9g. Live kPower SET(0) during attachment takes gLock and wins over a stale queued pre-ready ON.
    reset_counts(); gUserJoin = false; gLivePowerSet = false; gPower = true; gRawState = NW_STA_IDLE;
    gPreReadyConsumeIdx = 0; gPreReadyConsumeQueue[0] = 1; gPreReadyConsumeQueue[1] = 1;
    gDuringAttachHook = []() {
        apple80211req offRq{0, false, 24};
        assert(handle_power(offRq) == 0);
    };
    run_attach_handover();
    assert(gLivePowerSet && !gPower && gLastPowerArg == 0 && gPowerCalls == 1 && gRawState == NW_STA_OFF &&
           gPreReadyConsumeIdx == 2 && gLockDepth == 0 && gLockAcquires == 3);

    // 10. Link quality (State:/Network/Interface/en0/LinkQuality) thresholds and coalescing:
    gIf = 1; gPower = true; gLqmCalls = 0; gLastLqmSet = -999; gLastLinkQuality = -99;
    update_link_quality(true, -55);
    assert(gLastLqmSet == 100 && gLqmCalls == 1);
    update_link_quality(true, -60); // still GOOD -> coalesced
    assert(gLqmCalls == 1);
    update_link_quality(true, -75);
    assert(gLastLqmSet == 50 && gLqmCalls == 2);
    update_link_quality(true, -88);
    assert(gLastLqmSet == 20 && gLqmCalls == 3);
    update_link_quality(true, 0); // unknown initial RSSI on UP -> GOOD (100)
    assert(gLastLqmSet == 100 && gLqmCalls == 4);
    post_link(false); // radio still ON -> UNKNOWN (-1)
    assert(gLastLqmSet == -1 && gLqmCalls == 5);
    gPower = false;
    post_link(false); // radio OFF -> OFF (-2)
    assert(gLastLqmSet == -2 && gLqmCalls == 6 && gLinkUpMs == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wifi_power"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c++", "-", "-o", exe], text=True, check=True,
                           input=harness.replace("@CURSOR_DECL@", cursor_decl)
                                        .replace("@ON_SCAN_DONE@", on_scan_done)
                                        .replace("@CASE@", case_body)
                                        .replace("@CLEAR@", clear_body)
                                        .replace("@PHY@", phy_body)
                                        .replace("@SCAN@", scan_body)
                                        .replace("@ATTACH@", attach_body)
                                        .replace("@LQM@", lqm_body))
            subprocess.run([exe], check=True)

    def test_wifi_preready_request(self):
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#define SHENG_WIFI_SCAN_RESULT_BYTES 0x8e8
#define SHENG_WIFI_SCAN_ELEMENTS 0x8c
#define SHENG_WIFI_SCAN_ELEMENTS_BYTES 0x840
#define SHENG_WIFI_SCAN_TIMESTAMP 0x8d0
#define SHENG_WIFI_CAPS_BYTES 16
struct sheng_wifi_channel { uint32_t version, channel, flags; };
struct sheng_wifi_scan_result {
    uint32_t version;
    sheng_wifi_channel ch;
    int16_t rssi;
    uint16_t beacon_interval, capability;
    uint8_t bssid[6];
    uint8_t pad0[0x60 - 28];
    uint8_t ssid_length;
    uint8_t ssid[32];
    uint8_t pad1[0x8c - 0x60 - 33];
    uint8_t elements[SHENG_WIFI_SCAN_ELEMENTS_BYTES];
    uint16_t elements_length;
    uint8_t pad2[0x8d0 - 0x8c - SHENG_WIFI_SCAN_ELEMENTS_BYTES - 2];
    uint64_t timestamp;
    uint8_t pad3[0x8e8 - 0x8d0 - 8];
};
static inline void sheng_wifi_caps_fill(uint8_t *out) { memset(out, 0, SHENG_WIFI_CAPS_BYTES); out[0] = 0x55; }
static inline bool sheng_wifi_held_stale(uint32_t) { return false; }
static inline void sheng_wifi_scan_result_stamp(sheng_wifi_scan_result *, const uint8_t *, uint16_t, uint32_t, uint64_t, uint32_t) {}
#include "GaokunWifiMenu.h"

int main() {
    using namespace gkwlan;
    Reply out{};
    unsigned size = 0;
    PreReadyPower pwrState{};

    // Early read-only bind queries succeed cleanly while WCN6855 firmware is still loading.
    Request drv{}; drv.type = Driver; drv.len = 256;
    assert(preReadyRequest(drv, false, nullptr, 0, out, size, &pwrState) == 0 && size == 256 && !strcmp((char *)out.bytes, "nativewifi 1"));

    Request hw{}; hw.type = Hardware; hw.len = 256;
    assert(preReadyRequest(hw, false, nullptr, 0, out, size, &pwrState) == 0 && size == 256 && !strcmp((char *)out.bytes, "WCN6855"));

    Request pwr{}; pwr.type = Power; pwr.len = 24;
    assert(preReadyRequest(pwr, false, nullptr, 0, out, size, &pwrState) == 0 && size == 24 && out.word[0] == 1 && out.word[1] == 1 && out.word[2] == 0);

    Request st{}; st.type = State; st.len = 0;
    assert(preReadyRequest(st, false, nullptr, 0, out, size, &pwrState) == 0 && size == 0 && st.value == 0);

    Request op{}; op.type = Op; op.len = 0;
    assert(preReadyRequest(op, false, nullptr, 0, out, size, &pwrState) == 0 && op.value == 1);

    Request phy{}; phy.type = Phy; phy.len = 12;
    assert(preReadyRequest(phy, false, nullptr, 0, out, size, &pwrState) == 0 && size == 12 && out.word[0] == 1 && out.word[1] == kPhySupported && out.word[2] == 0);

    Request caps{}; caps.type = Caps; caps.len = SHENG_WIFI_CAPS_BYTES;
    assert(preReadyRequest(caps, false, nullptr, 0, out, size, &pwrState) == 0 && size == SHENG_WIFI_CAPS_BYTES && out.bytes[0] == 0x55);

    Request cc{}; cc.type = CountryCode; cc.len = 3;
    assert(preReadyRequest(cc, false, nullptr, 0, out, size, &pwrState) == 0 && size == 3 && !memcmp(out.bytes, "00\0", 3));

    Request ch{}; ch.type = Supported; ch.len = sizeof(Channels);
    assert(preReadyRequest(ch, false, nullptr, 0, out, size, &pwrState) == 0 && size == sizeof(Channels) && out.bands.version == 1 && out.bands.count == 20);
    assert((out.bands.list[0].flags & 0x80u) != 0);

    Request ssid{}; ssid.type = Ssid; ssid.len = 32;
    assert(preReadyRequest(ssid, false, nullptr, 0, out, size, &pwrState) == ENOENT);

    Request next{}; next.type = Next; next.len = sizeof(Result);
    assert(preReadyRequest(next, false, nullptr, 0, out, size, &pwrState) == EIO);

    // Set operations: radio actions report ENETDOWN; zero-length / short Power SET rejected with EINVAL.
    Request scan{}; scan.type = Scan; scan.len = 64;
    assert(preReadyRequest(scan, true, nullptr, 0, out, size, &pwrState) == ENETDOWN);
    Request assoc{}; assoc.type = Assoc; assoc.len = 64;
    assert(preReadyRequest(assoc, true, nullptr, 0, out, size, &pwrState) == ENETDOWN);

    Request pwrSetZero{}; pwrSetZero.type = Power; pwrSetZero.len = 0;
    assert(preReadyRequest(pwrSetZero, true, nullptr, 0, out, size, &pwrState) == EINVAL);
    uint8_t shortBuf[8]{};
    Request pwrSetShort{}; pwrSetShort.type = Power; pwrSetShort.len = 8;
    assert(preReadyRequest(pwrSetShort, true, shortBuf, 8, out, size, &pwrState) == EINVAL);
    assert(pwrState.consume() == -1);

    // Valid Power SET(0) is retained and consumed cleanly; last valid request wins.
    uint32_t offWords[6] = {1, 1, 0, 0, 0, 0};
    uint32_t onWords[6] = {1, 1, 1, 0, 0, 0};
    Request pwrSet{}; pwrSet.type = Power; pwrSet.len = 24;
    assert(preReadyRequest(pwrSet, true, reinterpret_cast<const uint8_t *>(offWords), 24, out, size, &pwrState) == 0);
    assert(pwrState.consume() == 0);
    assert(pwrState.consume() == -1);
    assert(preReadyRequest(pwrSet, true, reinterpret_cast<const uint8_t *>(offWords), 24, out, size, &pwrState) == 0);
    assert(preReadyRequest(pwrSet, true, reinterpret_cast<const uint8_t *>(onWords), 24, out, size, &pwrState) == 0);
    assert(pwrState.consume() == 1);
    assert(preReadyRequest(pwrSet, true, reinterpret_cast<const uint8_t *>(onWords), 24, out, size, &pwrState) == 0);
    assert(preReadyRequest(pwrSet, true, reinterpret_cast<const uint8_t *>(offWords), 24, out, size, &pwrState) == 0);
    assert(pwrState.consume() == 0);

    // Bounds checks
    Request badLen{}; badLen.type = Driver; badLen.len = dataMax + 1;
    assert(preReadyRequest(badLen, false, nullptr, 0, out, size, &pwrState) == EINVAL);
    Request zeroBuf{}; zeroBuf.type = Power; zeroBuf.len = 0;
    assert(preReadyRequest(zeroBuf, false, nullptr, 0, out, size, &pwrState) == EINVAL);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            for hdr in ("WifiScan.h", "WifiScanPolicy.h", "WifiScanResult.h"):
                (Path(tmp) / hdr).write_text("#pragma once\n")
            exe = Path(tmp) / "wifi_preready"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            f"-I{tmp}", f"-I{ROOT / 'board/gaokun3/package'}",
                            "-x", "c++", "-", "-o", exe], text=True, check=True,
                           input=harness)
            subprocess.run([exe], check=True)

    def test_wifi_mrrs_cfgwrite(self):
        # Verify adapt() lifts Ath12kWifi@61c3fac's 128 B MRRS clamp (0x80000008) to 512 B
        # without clobbering other Device Control bits or non-zero MRRS settings.
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
static uint32_t gCfg[1024]{};
static uint32_t gPcieCap = 0x70;
static bool cfgValid(uint32_t off, int size) { return (size == 1 || size == 2 || size == 4) && off < 4096 && !(off & (unsigned(size) - 1)); }
static uint32_t cfgOffset(int off) { const uint32_t o = uint32_t(off); return o & 0x80000000u ? gPcieCap + (o & 0x7fffffffu) : o; }
static int cfgWrite(int off, int size, uint32_t v) {
  if (!cfgValid(cfgOffset(off), size)) return EINVAL;
  if (uint32_t(off) == 0x80000008u && size == 2 && !(v & 0x7000u)) v |= 2u << 12;
  const uint32_t o = cfgOffset(off), at = (o & 0xffcu) / 4;
  if (size != 4) {
    const unsigned shift = (size == 2 ? (o & 2) : (o & 3)) * 8;
    const uint32_t mask = (size == 2 ? 0xffffu : 0xffu) << shift;
    v = (gCfg[at] & ~mask) | ((v << shift) & mask);
  }
  gCfg[at] = v;
  return 0;
}
int main() {
  // 128 B clamp (bits 14:12 == 0) is lifted to 512 B (code 2) while preserving lower bits.
  assert(cfgWrite(int(0x80000008u), 2, 0x081fu) == 0);
  assert((gCfg[0x78 / 4] & 0xffffu) == 0x281fu);
  // Explicit non-zero MRRS (e.g. 256 B, code 1) is preserved untouched.
  assert(cfgWrite(int(0x80000008u), 2, 0x181fu) == 0);
  assert((gCfg[0x78 / 4] & 0xffffu) == 0x181fu);
  // Unrelated register writes are untouched.
  assert(cfgWrite(0x04, 2, 0x0006u) == 0);
  assert((gCfg[1] & 0xffffu) == 0x0006u);
  return 0;
}
"""
        port_src = (ROOT / "tools/_lib/wifi/port.py").read_text()
        self.assertIn("if (uint32_t(off) == 0x80000008u && size == 2 && !(v & 0x7000u)) v |= 2u << 12;", port_src)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wifi_mrrs"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c++", "-", "-o", exe], text=True, check=True,
                           input=harness)
            subprocess.run([exe], check=True)

    def test_wifi_association_event_patch(self):
        patch = (ROOT / "board/gaokun3/patches/xnu/wifi-association-event.patch").read_text()
        added = "\n".join(line[1:] for line in patch.splitlines()
                          if line.startswith("+") and not line.startswith("+++"))
        self.assertIn("KEV_IEEE80211_CLASS ? MCLBYTES : MLEN", added)
        self.assertIn("m_getcl(wait, MT_DATA, 0)", added)
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef uint32_t u_int32_t;
#define MLEN 224u
#define MCLBYTES 2048u
#define KEV_VENDOR_APPLE 1u
#define KEV_IEEE80211_CLASS 6u
#define KEV_MSG_HEADER_SIZE 24u
#define MT_DATA 1
#define relaxed 0
#define os_atomic_inc(p, order) (++*(p))
struct kev_msg {
  uint32_t vendor_code, kev_class, kev_subclass, event_code;
  struct { uint32_t data_length; void *data_ptr; } dv[5];
};
struct mbuf { unsigned m_len; unsigned char data[MCLBYTES]; };
static struct { unsigned kes_toobig, kes_nomem; } kevtstat;
static unsigned small_allocs, cluster_allocs;
static int fail_alloc;
static struct mbuf *m_get(int wait, int type) {
  (void)wait; (void)type; ++small_allocs;
  return fail_alloc ? NULL : (struct mbuf *)calloc(1, sizeof(struct mbuf));
}
static struct mbuf *m_getcl(int wait, int type, int flags) {
  (void)wait; (void)type; (void)flags; ++cluster_allocs;
  return fail_alloc ? NULL : (struct mbuf *)calloc(1, sizeof(struct mbuf));
}
static int check_post(struct kev_msg *event_msg, int wait, unsigned *out_total) {
  struct mbuf *m = NULL;
  u_int32_t total_size;
  int i;
  u_int32_t maximum = event_msg->vendor_code == KEV_VENDOR_APPLE &&
      event_msg->kev_class == KEV_IEEE80211_CLASS ? MCLBYTES : MLEN;
  total_size = KEV_MSG_HEADER_SIZE;
  for (i = 0; i < 5; i++) {
    if (event_msg->dv[i].data_length == 0) {
      break;
    }
    if (event_msg->dv[i].data_length > maximum - total_size) {
      os_atomic_inc(&kevtstat.kes_toobig, relaxed);
      return EMSGSIZE;
    }
    total_size += event_msg->dv[i].data_length;
  }
  m = total_size > MLEN ? m_getcl(wait, MT_DATA, 0) : m_get(wait, MT_DATA);
  if (m == 0) {
    os_atomic_inc(&kevtstat.kes_nomem, relaxed);
    return ENOMEM;
  }
  *out_total = total_size;
  free(m);
  return 0;
}
int main(void) {
  char name[16] = "en0";
  unsigned char payload[540];
  memset(payload, 0x5a, sizeof payload);
  unsigned total = 0;
  struct kev_msg ev = { KEV_VENDOR_APPLE, KEV_IEEE80211_CLASS, 1, 9,
                        {{16, name}, {540, payload}, {0, NULL}, {0, NULL}, {0, NULL}} };
  // 540-byte macOS 27 association result allocates an mbuf cluster instead of failing EMSGSIZE.
  assert(check_post(&ev, 0, &total) == 0 && total == 580 && cluster_allocs == 1 && small_allocs == 0);
  // Small Wi-Fi event stays on single mbuf.
  ev.dv[1].data_length = 4;
  assert(check_post(&ev, 0, &total) == 0 && total == 44 && small_allocs == 1 && cluster_allocs == 1);
  // Non-IEEE80211 540-byte event still rejected with EMSGSIZE.
  ev.dv[1].data_length = 540; ev.kev_class = 1;
  assert(check_post(&ev, 0, &total) == EMSGSIZE && cluster_allocs == 1);
  // Overflow & >MCLBYTES bounds rejected safely.
  ev.kev_class = KEV_IEEE80211_CLASS;
  ev.dv[1].data_length = UINT32_MAX;
  assert(check_post(&ev, 0, &total) == EMSGSIZE);
  ev.dv[1].data_length = MCLBYTES;
  assert(check_post(&ev, 0, &total) == EMSGSIZE);
  // Allocation failure maps cleanly to ENOMEM.
  ev.dv[1].data_length = 540; fail_alloc = 1;
  assert(check_post(&ev, 0, &total) == ENOMEM && kevtstat.kes_toobig == 3 && kevtstat.kes_nomem == 1);
  return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wifi_assoc_ev"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c", "-", "-o", exe], text=True, check=True,
                           input=harness)
            subprocess.run([exe], check=True)

    def test_wifi_core_reconnect_and_bss_expire(self):
        # Verify adapt_control(), adapt_mainline(), and adapt_netdev() compile and behave
        # correctly under ASan/UBSan:
        # - snapshot_build() & scan_snapshot() select by last-seen time (never insertion
        #   order), preserve the joined BSSID, keep the 256/128 and 512 KiB caps, and never
        #   reorder rdev->bss_list (tested at 129 and 257 BSSs with refreshed early entries).
        # - unscoped scans skip 6 GHz and pass NULL ssids when n_ssids == 0.
        # - begin_attempt() and set_power() drain deferred teardown until BOTH lx_pump()
        #   and rdev->scan_req/scan_msg clear BEFORE generation++ (tested at 2, 5, and >64
        #   pump rounds, where >64 returns -EBUSY without advancing generation prematurely).
        # - stopped_queues resets on open/close.
        ctrl_stub = (
            "  request->req.ssids = (void *)((u8 *)request + ssid_offset);\n"
            "  request->req.n_ssids = ssid_bytes / 33;\n"
            "    request->req.rates[band] = (1U << supported->n_bitrates) - 1;\n"
            "    if (freq_bytes) continue;\n"
            "  request->req.scan_start = jiffies; request->req.tsf_report_link_id = -1;\n"
            "static int snapshot_build(struct cfg80211_registered_device *rdev) {\n"
            "  snapshot_free(); struct bss_snapshot **tail = &snapshot;\n"
            "  size_t memory = 0; unsigned count = 0;\n"
            "  int result = 0;\n"
            "  rcu_read_lock(); spin_lock_bh(&rdev->bss_lock);\n"
            "  struct cfg80211_internal_bss *entry;\n"
            "  list_for_each_entry(entry, &rdev->bss_list, list) {\n"
            "    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);\n"
            "    if (!ies || !entry->pub.channel) continue;\n"
            "    if (count == 256 || ies->len > 7800 || memory + sizeof(struct bss_snapshot) + ies->len + 192 > 512 * 1024) {\n"
            "      result = -ENOBUFS; break;\n"
            "    }\n"
            "    struct bss_snapshot *item = kmalloc(sizeof(*item) + ies->len + 192, GFP_ATOMIC);\n"
            "    if (!item) { result = -ENOMEM; break; }\n"
            "    item->id = entry->id; item->length = ies->len; item->next = NULL; *tail = item; tail = &item->next;\n"
            "    memory += sizeof(*item) + ies->len + 192; count++;\n"
            "  }\n"
            "  spin_unlock_bh(&rdev->bss_lock); rcu_read_unlock();\n"
            "  if (result) snapshot_free();\n"
            "  return result;\n"
            "}\n"
            "int nw_cfg80211_begin_attempt(void) {\n"
            "  if (!owner || !primary) return -ENOTCONN;\n"
            "  if (!radio_enabled) return -ERFKILL;\n"
            "  rtnl_lock(); dev_close(primary); generation++; snapshot_free();\n"
            "  int result = dev_open(primary, NULL); rtnl_unlock();\n"
            "  return result;\n"
            "}\n"
            "int nw_cfg80211_set_power(int enabled) {\n"
            "  if (!primary) return -ENODEV;\n"
            "  if (radio_enabled == !!enabled && (!enabled || netif_running(primary))) return 0;\n"
            "  rtnl_lock();\n"
            "  if (!enabled) { radio_enabled = false; dev_close(primary); }\n"
            "  generation++; snapshot_free();\n"
            "  int result = enabled ? dev_open(primary, NULL) : 0;\n"
            "  if (enabled) radio_enabled = result == 0;\n"
            "  rtnl_unlock(); return result;\n"
            "}\n"
        )
        ctrl = adapt_control(ctrl_stub)
        self.assertIn("cfg80211_bss_expire(rdev);", ctrl)
        self.assertIn("band == NL80211_BAND_6GHZ", ctrl)
        self.assertIn("request->req.n_ssids ?", ctrl)
        self.assertIn("teardown_scan_pending()", ctrl)
        self.assertNotIn("result = -ENOBUFS", ctrl)

        snap_fn = ctrl[ctrl.index("static int snapshot_build"):ctrl.index("static bool teardown_scan_pending")]
        attempt_fn = ctrl[ctrl.index("static bool teardown_scan_pending"):ctrl.index("int nw_cfg80211_set_power")]
        power_fn = ctrl[ctrl.index("int nw_cfg80211_set_power"):]

        ml_stub = (
            "static void scan_snapshot(struct net_device *dev) {\n"
            "  struct cfg80211_registered_device *rdev = wiphy_to_rdev(dev->ieee80211_ptr->wiphy);\n"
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
            "    struct nw_bss_info *out = &bsses[place]; memset(out, 0, sizeof(*out)); bss_heard[place] = heard;\n"
            "    memcpy(out->bssid, entry->pub.bssid, ETH_ALEN);\n"
            "    out->freq_mhz = entry->pub.channel->center_freq;\n"
            "    out->signal_dbm = entry->pub.signal / 100;\n"
            "    out->ie_len = (unsigned)ies->len;\n"
            "    out->ssid_len = entry->ssid_len;\n"
            "    memcpy(out->ssid, entry->ssid, entry->ssid_len);\n"
            "  }\n"
            "  nw_wifi_stats.bss_seen = bss_count;\n"
            "  lx_shared_spin_unlock(&boundary_lock); spin_unlock_bh(&rdev->bss_lock); rcu_read_unlock();\n"
            "}\n"
            "    } else {\n"
            "      nw_wifi_stats.last_err = result;\n"
            "      /* An unsuccessful enable remains off; a new UI request can retry it. */\n"
            "  case NW_CONTROL_ASSOC_RESULT: {\n"
            "    if (nw_control_get_u32(view, NW_CONTROL_ATTR_STATUS_CODE, &value) || value) {\n"
            "      join_waiting = false;\n"
            "      clear_connection(NW_STA_IDLE); status.result = NW_RES_REJECTED;\n"
            "  case NW_CONTROL_DISCONNECTED: {\n"
            "    bool notify = status.state == NW_STA_UP;\n"
            "    bool failed_join = join_waiting; join_waiting = false;\n"
            "    clear_connection(status.state == NW_STA_OFF ? NW_STA_OFF : NW_STA_IDLE); epoch++;\n"
            "    if (result) {\n"
            "      join_waiting = false;\n"
            "      clear_connection(NW_STA_IDLE); status.result = status_result(result);\n"
            "    if (!result) result = nw_cfg80211_event_send(&b);\n"
            "    if (!result) {\n"
            "      lx_shared_spin_lock(&boundary_lock);\n"
            "      if (!memcmp(&ui, &pending, sizeof(ui))) {\n"
            "        memzero_explicit(&ui, sizeof(ui));\n"
            "        if (pending.operation == NW_CONTROL_SCAN_REQUEST && status.state == NW_STA_IDLE) status.state = NW_STA_SCANNING;\n"
            "        if (pending.operation == NW_CONTROL_JOIN_REQUEST) { status.state = NW_STA_AUTH; status.result = NW_RES_OK; epoch++; }\n"
            "      }\n"
            "      lx_shared_spin_unlock(&boundary_lock);\n"
            "    }\n"
        )
        ml = adapt_mainline(ml_stub)
        self.assertEqual(ml.count("ui.operation = NW_CONTROL_DISCONNECT_REQUEST;"), 3)
        self.assertIn("result == -ENOTCONN || result == -ERFKILL", ml)
        self.assertIn("} else if (result != -EBUSY) {", ml)
        ui_snap_fn = ml[ml.index("static void scan_snapshot"):ml.index("\n    } else if (result != -EBUSY) {")]

        nd_stub = (
            "  int result = notifier_to_errno(notify_device(dev, NETDEV_PRE_UP));\n"
            "  if (result) return result;\n"
            "  dev->running = true;\n"
            "  if (dev->netdev_ops && dev->netdev_ops->ndo_stop) dev->netdev_ops->ndo_stop(dev);\n"
            "  dev->flags &= ~IFF_UP; notify_device(dev, NETDEV_DOWN); return 0;\n"
        )
        nd = adapt_netdev(nd_stub)
        self.assertEqual(nd.count("dev->stopped_queues = 0;"), 2)

        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifndef ERFKILL
#define ERFKILL 132
#endif
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define ETH_ALEN 6
#define UI_BSS_MAX 128
#define HELD_MS 120000ULL
#define NW_STA_IDLE 1
#define NW_STA_AUTH 3
#define NW_STA_UP 5
#define GFP_ATOMIC 0
#define kmalloc(sz, f) malloc(sz)
#define kfree(p) free(p)
#define rcu_read_lock() do { ++g_rcu_depth; } while (0)
#define rcu_read_unlock() do { assert(g_rcu_depth > 0); --g_rcu_depth; } while (0)
#define rcu_dereference(p) (p)
#define spin_lock_bh(l) do { assert(!*(l)); *(l) = 1; } while (0)
#define spin_unlock_bh(l) do { assert(*(l)); *(l) = 0; } while (0)
#define lx_shared_spin_lock(l) spin_lock_bh(l)
#define lx_shared_spin_unlock(l) spin_unlock_bh(l)
#define list_entry(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define list_for_each_entry(pos, head, member) \
  for (pos = list_entry((head)->next, __typeof__(*pos), member); \
       &pos->member != (head); \
       pos = list_entry(pos->member.next, __typeof__(*pos), member))
struct list_head { struct list_head *next, *prev; };
static inline void INIT_LIST_HEAD(struct list_head *h) { h->next = h; h->prev = h; }
static inline void list_add_tail(struct list_head *n, struct list_head *h) {
  n->next = h; n->prev = h->prev; h->prev->next = n; h->prev = n;
}
static inline void list_del(struct list_head *e) { e->prev->next = e->next; e->next->prev = e->prev; }
static inline bool ether_addr_equal(const u8 *a, const u8 *b) { return memcmp(a, b, ETH_ALEN) == 0; }

struct ieee80211_channel { u32 center_freq; };
struct cfg80211_bss_ies { size_t len; };
struct cfg80211_bss {
  struct cfg80211_bss_ies *ies;
  struct ieee80211_channel *channel;
  u8 bssid[ETH_ALEN];
  int signal;
};
struct cfg80211_internal_bss {
  struct list_head list;
  struct cfg80211_bss pub;
  unsigned long ts;
  unsigned id;
  u8 ssid[32];
  u8 ssid_len;
};
struct wiphy { int unused; };
struct cfg80211_registered_device {
  struct wiphy wiphy;
  int bss_lock;
  struct list_head bss_list;
  void *scan_req;
  void *scan_msg;
};
static inline struct cfg80211_registered_device *wiphy_to_rdev(struct wiphy *w) {
  return list_entry(w, struct cfg80211_registered_device, wiphy);
}
struct wireless_dev {
  struct wiphy *wiphy;
  u8 connected;
  struct { struct { u8 connected_addr[ETH_ALEN]; } client; } u;
  struct { struct { struct cfg80211_internal_bss *current_bss; } client; } links[1];
};
struct bss_snapshot { struct bss_snapshot *next; size_t length; unsigned id; u8 bytes[]; };
struct net_device { bool running; bool carrier; unsigned long stopped_queues; struct wireless_dev *ieee80211_ptr; };

struct nw_bss_info { u8 bssid[ETH_ALEN]; u32 freq_mhz; int signal_dbm; unsigned ie_len; u8 ssid[32]; u8 ssid_len; };
struct nw_wifi_status { unsigned state; u8 bssid[ETH_ALEN]; };
static struct { unsigned bss_seen; } nw_wifi_stats;
static struct nw_wifi_status status;
static struct nw_bss_info bsses[UI_BSS_MAX];
static u64 bss_heard[UI_BSS_MAX];
static unsigned bss_count;
static int boundary_lock;

static int g_rcu_depth, g_rtnl_locked;
static unsigned long jiffies = 100000;
static struct bss_snapshot *snapshot;
static struct cfg80211_registered_device g_rdev;
static struct wireless_dev g_wdev = { .wiphy = &g_rdev.wiphy };
static struct net_device g_dev = { .ieee80211_ptr = &g_wdev };
static struct net_device *primary = &g_dev;
static uint64_t owner = 1, generation = 10;
static bool radio_enabled = true;
static int g_now_calls, g_expire_calls, g_close_calls, g_open_calls, g_carrier_off_calls;
static int g_pump_calls, g_idle_calls, g_rcu_barriers, g_pending_pumps, g_close_pumps = 2;
static int g_scan_token = 1;
static uint64_t g_scan_done_gen;
static bool g_drop_owner_in_pump;

static void snapshot_free(void) {
  while (snapshot) { struct bss_snapshot *n = snapshot->next; free(snapshot); snapshot = n; }
}
static u64 lx_now_ms(void) { ++g_now_calls; return jiffies; }
static u64 lx_boottime_ns(void) { return (u64)jiffies * 1000000ULL; }
static u64 heard_at(unsigned long stamp) { return (u64)stamp; }
static void lx_idle(unsigned ms) { (void)ms; ++g_idle_calls; }
static void cfg80211_bss_expire(struct cfg80211_registered_device *rdev) {
  assert(rdev->bss_lock == 1);
  ++g_expire_calls;
  for (struct list_head *p = rdev->bss_list.next, *n = p->next; p != &rdev->bss_list; p = n, n = p->next) {
    struct cfg80211_internal_bss *b = list_entry(p, struct cfg80211_internal_bss, list);
    if ((long)(b->ts - (jiffies - 30000UL)) < 0) list_del(p);
  }
}
static void rtnl_lock(void) { assert(!g_rtnl_locked); g_rtnl_locked = 1; }
static void rtnl_unlock(void) { assert(g_rtnl_locked); g_rtnl_locked = 0; }
static bool netif_running(struct net_device *d) { return d->running; }
static int dev_close(struct net_device *d) {
  assert(g_rtnl_locked); ++g_close_calls; d->running = false; d->stopped_queues = 0;
  g_pending_pumps = g_close_pumps;
  if (g_pending_pumps > 0) g_rdev.scan_req = &g_scan_token;
  return 0;
}
static int dev_open(struct net_device *d, void *ext) {
  (void)ext; assert(g_rtnl_locked); ++g_open_calls; d->stopped_queues = 0; d->running = true; return 0;
}
static void netif_carrier_off(struct net_device *d) { ++g_carrier_off_calls; d->carrier = false; }
static int lx_pump(void) {
  assert(!g_rtnl_locked);
  ++g_pump_calls;
  if (g_pending_pumps > 0) {
    --g_pending_pumps;
    if (g_pending_pumps == 1) {
      // Transition scan_req -> scan_msg on penultimate pump
      g_rdev.scan_req = NULL;
      g_rdev.scan_msg = &g_scan_token;
    } else if (g_pending_pumps == 0) {
      g_rdev.scan_req = NULL;
      g_rdev.scan_msg = NULL;
      g_scan_done_gen = generation; // must still see OLD generation!
      if (g_drop_owner_in_pump) owner = 0;
    }
    return 1;
  }
  return 0;
}
static void rcu_barrier(void) { assert(!g_rtnl_locked); ++g_rcu_barriers; }

@SNAP@
@ATTEMPT@
@POWER@
@UISNAP@

static unsigned connect_pick_freq(const char *ssid, size_t len) {
  int best = -200;
  unsigned freq = 0;
  for (unsigned i = 0; i < bss_count; i++) {
    if (bsses[i].ssid_len != len || memcmp(bsses[i].ssid, ssid, len) || bsses[i].signal_dbm <= best) continue;
    best = bsses[i].signal_dbm; freq = bsses[i].freq_mhz;
  }
  return freq;
}

static void fill_bssid(u8 out[ETH_ALEN], unsigned id) {
  out[0] = 0x02; out[1] = 0x11; out[2] = 0x22;
  out[3] = (u8)((id >> 16) & 0xff); out[4] = (u8)((id >> 8) & 0xff); out[5] = (u8)(id & 0xff);
}

int main(void) {
  static struct cfg80211_internal_bss bss[321];
  static struct cfg80211_bss_ies ie_small = { 128 }, ie_huge = { 8000 }, ie_large = { 7000 };
  static struct ieee80211_channel ch24 = { 2437 }, ch5 = { 5180 };

  // 1. Control snapshot: 257 valid BSSs (~2s old) + refreshed early entry bss[20] (age 0)
  //    must keep bss[20] at head of 256-entry snapshot WITHOUT reordering rdev->bss_list.
  memset(&g_rdev, 0, sizeof(g_rdev));
  INIT_LIST_HEAD(&g_rdev.bss_list);
  g_wdev.connected = 0;
  for (unsigned i = 0; i < 257; ++i) {
    memset(&bss[i], 0, sizeof(bss[i]));
    bss[i].id = i; bss[i].ts = jiffies - 2000UL;
    bss[i].pub.ies = &ie_small; bss[i].pub.channel = &ch24; bss[i].pub.signal = -6500;
    fill_bssid(bss[i].pub.bssid, i);
    list_add_tail(&bss[i].list, &g_rdev.bss_list);
  }
  bss[20].ts = jiffies; // refreshed in place, NOT moved in rdev->bss_list
  assert(snapshot_build(&g_rdev) == 0 && g_rcu_depth == 0 && !g_rdev.bss_lock);
  assert(list_entry(g_rdev.bss_list.next, struct cfg80211_internal_bss, list) == &bss[0]);
  assert(list_entry(g_rdev.bss_list.prev, struct cfg80211_internal_bss, list) == &bss[256]);
  unsigned n = 0; bool saw20 = false;
  for (struct bss_snapshot *s = snapshot; s; s = s->next) {
    if (n == 0) assert(s->id == 20);
    if (s->id == 20) saw20 = true;
    ++n;
  }
  assert(n == 256 && saw20);
  snapshot_free();

  // 2. Control snapshot: joined BSSID (older bss[5]) is ALWAYS preserved first even with
  //    257 newer entries AND under the 512 KiB memory cap.
  g_wdev.connected = 1;
  fill_bssid(g_wdev.u.client.connected_addr, 5);
  g_wdev.links[0].client.current_bss = &bss[5];
  bss[5].ts = jiffies - 10000UL;
  for (unsigned i = 0; i < 257; ++i) if (i != 5) bss[i].ts = jiffies - 100UL;
  assert(snapshot_build(&g_rdev) == 0);
  assert(snapshot && snapshot->id == 5);
  snapshot_free();

  // 3. Control snapshot: 20 expired + 300 fresh + 1 oversized (8000 B) IE -> returns 0,
  //    expires stale entries, skips oversized IE, retains 256 freshest (joined first).
  INIT_LIST_HEAD(&g_rdev.bss_list);
  g_wdev.connected = 0; g_wdev.links[0].client.current_bss = NULL;
  for (unsigned i = 0; i < 20; ++i) {
    bss[i].id = i; bss[i].ts = jiffies - 60000UL;
    bss[i].pub.ies = &ie_small; bss[i].pub.channel = &ch24;
    list_add_tail(&bss[i].list, &g_rdev.bss_list);
  }
  for (unsigned i = 20; i < 320; ++i) {
    bss[i].id = i; bss[i].ts = jiffies - 1000UL + i;
    bss[i].pub.ies = (i == 319) ? &ie_huge : &ie_small;
    bss[i].pub.channel = &ch24;
    list_add_tail(&bss[i].list, &g_rdev.bss_list);
  }
  assert(snapshot_build(&g_rdev) == 0 && snapshot && snapshot->id == 318);
  n = 0; for (struct bss_snapshot *s = snapshot; s; s = s->next) ++n;
  assert(n == 256);
  snapshot_free();

  // 4. Control snapshot: 512 KiB memory budget cap stops cleanly and preserves joined BSSID.
  INIT_LIST_HEAD(&g_rdev.bss_list);
  g_wdev.connected = 1; fill_bssid(g_wdev.u.client.connected_addr, 1003);
  g_wdev.links[0].client.current_bss = &bss[3];
  for (unsigned i = 0; i < 120; ++i) {
    bss[i].id = 1000 + i; bss[i].ts = jiffies - 500UL + (i == 3 ? 0 : i);
    bss[i].pub.ies = &ie_large; bss[i].pub.channel = &ch24;
    fill_bssid(bss[i].pub.bssid, 1000 + i);
    list_add_tail(&bss[i].list, &g_rdev.bss_list);
  }
  assert(snapshot_build(&g_rdev) == 0 && snapshot && snapshot->id == 1003);
  unsigned big_n = 0;
  for (struct bss_snapshot *s = snapshot; s; s = s->next) ++big_n;
  assert(big_n > 60 && big_n < 120);
  snapshot_free();

  // 5. UI scan_snapshot (IDLE): 129 valid BSSs (~2s old), refresh bss[0] in place
  //    (unique SSID, 5180 MHz, -32 dBm, age 0) -> stays visible in 128-entry UI,
  //    first join picks 5180 MHz, and rdev->bss_list order stays unchanged.
  INIT_LIST_HEAD(&g_rdev.bss_list);
  memset(&status, 0, sizeof(status)); status.state = NW_STA_IDLE;
  for (unsigned i = 0; i < 129; ++i) {
    memset(&bss[i], 0, sizeof(bss[i]));
    bss[i].id = i; bss[i].ts = jiffies - 2000UL;
    bss[i].pub.ies = &ie_small; bss[i].pub.channel = &ch24; bss[i].pub.signal = -7000;
    fill_bssid(bss[i].pub.bssid, i);
    bss[i].ssid_len = 5; memcpy(bss[i].ssid, "Other", 5);
    list_add_tail(&bss[i].list, &g_rdev.bss_list);
  }
  bss[0].ts = jiffies; bss[0].pub.channel = &ch5; bss[0].pub.signal = -3200;
  bss[0].ssid_len = 6; memcpy(bss[0].ssid, "Target", 6);
  scan_snapshot(&g_dev);
  assert(bss_count == UI_BSS_MAX && nw_wifi_stats.bss_seen == UI_BSS_MAX);
  assert(list_entry(g_rdev.bss_list.next, struct cfg80211_internal_bss, list) == &bss[0]);
  assert(list_entry(g_rdev.bss_list.prev, struct cfg80211_internal_bss, list) == &bss[128]);
  assert(bsses[0].freq_mhz == 5180 && bsses[0].signal_dbm == -32);
  assert(connect_pick_freq("Target", 6) == 5180);

  // 6. UI scan_snapshot (JOINED): joined to stale bss[0] (> HELD_MS) among 129 fresh BSSs
  //    still preserves joined bss[0] at slot 0.
  status.state = NW_STA_UP; fill_bssid(status.bssid, 0);
  bss[0].ts = jiffies - 200000UL;
  for (unsigned i = 1; i < 129; ++i) bss[i].ts = jiffies - 500UL;
  scan_snapshot(&g_dev);
  assert(bss_count == UI_BSS_MAX && ether_addr_equal(bsses[0].bssid, status.bssid));

  // 7. Teardown drain at 2 pumps and 5 pumps: drains ALL rounds + rdev->scan_req/scan_msg
  //    on old generation BEFORE bumping generation++ and reopening.
  g_dev.running = true; g_dev.carrier = true; g_dev.stopped_queues = 0x3;
  generation = 10; owner = 1; radio_enabled = true; g_scan_done_gen = 0; g_close_pumps = 2;
  assert(nw_cfg80211_begin_attempt() == 0);
  assert(g_scan_done_gen == 10 && generation == 11 && !g_rdev.scan_req && !g_rdev.scan_msg);
  assert(!g_dev.carrier && g_dev.running && g_dev.stopped_queues == 0 && !g_rtnl_locked);

  // 5-pump teardown must NOT reopen early on generation 12 while scan_req/scan_msg is pending!
  g_dev.running = true; g_scan_done_gen = 0; g_close_pumps = 5;
  assert(nw_cfg80211_begin_attempt() == 0);
  assert(g_scan_done_gen == 11 && generation == 12 && !g_rdev.scan_req && !g_rdev.scan_msg && g_dev.running);

  // 8. >64-pump teardown (70 pumps): first begin_attempt returns -EBUSY WITHOUT bumping
  //    generation or calling dev_open(); retry completes remaining 6 pumps on generation 12,
  //    then bumps to 13 and opens.
  g_dev.running = true; g_scan_done_gen = 0; g_close_pumps = 70; g_open_calls = 0;
  assert(nw_cfg80211_begin_attempt() == -EBUSY);
  assert(generation == 12 && g_open_calls == 0 && !g_dev.running && (g_rdev.scan_req || g_rdev.scan_msg));
  assert(nw_cfg80211_begin_attempt() == 0);
  assert(g_scan_done_gen == 12 && generation == 13 && g_open_calls == 1 && g_dev.running && !g_rdev.scan_req && !g_rdev.scan_msg);

  // 9. Owner drop during teardown fails closed with -ENOTCONN.
  g_drop_owner_in_pump = true; g_open_calls = 0; g_close_pumps = 2;
  assert(nw_cfg80211_begin_attempt() == -ENOTCONN && g_open_calls == 0 && !g_rtnl_locked);
  g_drop_owner_in_pump = false; owner = 1;

  // 10. set_power(0) at 5 pumps and 70 pumps never advances generation while scan pending.
  g_dev.running = true; g_dev.carrier = true; g_scan_done_gen = 0; generation = 20; g_close_pumps = 5;
  assert(nw_cfg80211_set_power(0) == 0);
  assert(g_scan_done_gen == 20 && generation == 21 && !radio_enabled && !g_dev.running && !g_rdev.scan_req && !g_rdev.scan_msg);

  radio_enabled = true; g_dev.running = true; g_scan_done_gen = 0; generation = 30; g_close_pumps = 70;
  assert(nw_cfg80211_set_power(0) == -EBUSY && generation == 30 && !radio_enabled && !g_dev.running);
  assert(nw_cfg80211_set_power(0) == 0 && g_scan_done_gen == 30 && generation == 31 && !g_rdev.scan_req && !g_rdev.scan_msg);

  // 11. Async firmware scan-abort (lx_pump() returns 0 while scan_req still pending):
  //     teardown_drain calls lx_idle(1) and returns -EBUSY instead of advancing generation.
  radio_enabled = true; g_dev.running = true; g_close_pumps = 0; generation = 40;
  g_rdev.scan_req = &g_scan_token;
  int idle_before = g_idle_calls;
  assert(nw_cfg80211_begin_attempt() == -EBUSY && generation == 40 && g_idle_calls > idle_before);
  g_rdev.scan_req = NULL;
  assert(nw_cfg80211_begin_attempt() == 0 && generation == 41 && g_dev.running);
  assert(g_now_calls >= 4 && g_expire_calls >= 4 && g_close_calls >= 5 &&
         g_carrier_off_calls >= 5 && g_pump_calls >= 100 && g_rcu_barriers >= 7);
  return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wifi_core_reconnect"
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c", "-", "-o", exe], text=True, check=True,
                           input=harness.replace("@SNAP@", snap_fn)
                                        .replace("@ATTEMPT@", attempt_fn)
                                        .replace("@POWER@", power_fn)
                                        .replace("@UISNAP@", ui_snap_fn))
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
