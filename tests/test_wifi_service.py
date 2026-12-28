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
from wifi.port import adapt_net


class WifiService(unittest.TestCase):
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

    def test_wifi_power_idempotent(self):
        stub = (
            '  mbuf_pkthdr_setlen(m, length); mbuf_pkthdr_setrcvif(m, gIf);\n'
            '  mbuf_pkthdr_setheader(m, mbuf_data(m)); mbuf_adj(m, 14);   // the stack wants the Ethernet header apart from the payload\n'
            '    case kPower: { uint32_t in[6]; if (copy_in(rq, in, sizeof in)) return EFAULT; '
            'gUserJoin = true; gPower = in[2] != 0; log(6, "wifi-net: power set %u", in[2]); '
            'if (!gPower) disconnect_user(); nw_wifi_power(gPower); sheng_wifi_wake(); '
            'post_event(kEvPowerChanged, nullptr, 0); return 0; }\n'
        )
        adapted = adapt_net(stub)
        tap_pos = adapted.index('bpf_tap_in(gIf, DLT_EN10MB, m, nullptr, 0);')
        adj_pos = adapted.index('mbuf_adj(m, 14);')
        self.assertLess(tap_pos, adj_pos)
        case_body = adapted[adapted.index('    case kPower: {'):adapted.index('\nextern "C" void gaokun_wifi_power_ready')]
        harness = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
enum { kPower = 1, kEvPowerChanged = 1 };
enum { NW_STA_OFF = 0, NW_STA_IDLE = 1, NW_STA_SCAN = 2, NW_STA_UP = 5 };
struct nw_wifi_status { uint32_t state; };
struct apple80211req { uint32_t val; bool fail; };
static bool gUserJoin = false, gPower = true;
static uint32_t gRawState = NW_STA_UP;
static int gDisconnects = 0, gPowerCalls = 0, gLastPowerArg = -1, gWakes = 0, gEvents = 0;
static int copy_in(apple80211req &rq, uint32_t *in, size_t n) {
    if (rq.fail) return EFAULT;
    memset(in, 0, n);
    in[2] = rq.val;
    return 0;
}
static void log(int, const char *, ...) {}
static void nw_wifi_status_get(nw_wifi_status *out) { out->state = gRawState; }
static void disconnect_user() { ++gDisconnects; }
static void nw_wifi_power(bool on) { ++gPowerCalls; gLastPowerArg = on ? 1 : 0; gRawState = on ? NW_STA_IDLE : NW_STA_OFF; }
static void sheng_wifi_wake() { ++gWakes; }
static void post_event(int ev, const void *, size_t) { assert(ev == kEvPowerChanged); ++gEvents; }
static int handle(apple80211req &rq) {
    switch (kPower) {
@CASE@
    }
    return EINVAL;
}
static void reset_counts() { gDisconnects = gPowerCalls = gWakes = gEvents = 0; gLastPowerArg = -1; }
int main() {
    // 1. Redundant power=1 while associated: must NOT clear connection or wake worker.
    gUserJoin = false; gPower = true; gRawState = NW_STA_UP; reset_counts();
    apple80211req r1{1, false};
    assert(handle(r1) == 0 && gUserJoin && gPower && gRawState == NW_STA_UP);
    assert(gPowerCalls == 0 && gDisconnects == 0 && gWakes == 0 && gEvents == 1);

    // 2. Redundant power=1 during scan/idle: must NOT abort scan.
    const uint32_t onStates[] = {NW_STA_SCAN, NW_STA_IDLE};
    for (uint32_t st : onStates) {
        gPower = true; gRawState = st; reset_counts();
        apple80211req r{1, false};
        assert(handle(r) == 0 && gPower && gRawState == st && gPowerCalls == 0 && gEvents == 1);
    }

    // 3. power=1 while underlying radio is OFF: must still power radio on.
    gPower = true; gRawState = NW_STA_OFF; reset_counts();
    apple80211req r3{1, false};
    assert(handle(r3) == 0 && gPower && gRawState == NW_STA_IDLE);
    assert(gPowerCalls == 1 && gLastPowerArg == 1 && gWakes == 1 && gEvents == 1);

    // 4. power=0 while associated: must disconnect and power radio off.
    gPower = true; gRawState = NW_STA_UP; reset_counts();
    apple80211req r4{0, false};
    assert(handle(r4) == 0 && !gPower && gRawState == NW_STA_OFF);
    assert(gDisconnects == 1 && gPowerCalls == 1 && gLastPowerArg == 0 && gWakes == 1 && gEvents == 1);

    // 5. power=1 after power=0: must power radio back on.
    reset_counts();
    apple80211req r5{1, false};
    assert(handle(r5) == 0 && gPower && gRawState == NW_STA_IDLE);
    assert(gDisconnects == 0 && gPowerCalls == 1 && gLastPowerArg == 1 && gWakes == 1 && gEvents == 1);

    // 6. copy_in failure returns EFAULT with zero side effects.
    gPower = true; gRawState = NW_STA_UP; reset_counts();
    apple80211req r6{0, true};
    assert(handle(r6) == EFAULT && gPower && gPowerCalls == 0 && gEvents == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wifi_power"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-x", "c++", "-", "-o", exe], text=True, check=True,
                           input=harness.replace("@CASE@", case_body))
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
