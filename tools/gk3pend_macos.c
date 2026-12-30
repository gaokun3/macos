// SPDX-License-Identifier: BSD-2-Clause-Patent
// gk3pend-macos: Huawei MateBook E Go (gaokun3) M-Pencil USB MCU companion daemon.
// Talks to unclaimed 12d1:10b8 Interface #1 (Bulk OUT 0x02 / Bulk IN 0x85) via IOKit:
//   - Factory handshake (0x7101, 0x7701, 0x0000, D0 time + 0x66)
//   - Pair status ACK (0x12 -> 0x6500) and event ACKs (0x8001)
//   - Gaokun3 pen init parameters (0x7D01) on connect (0x71=1) and dock (0x28)
//   - Auto-pairing on dock (0x15 -> 0x2E -> 0x1501 after 1.5s)
//   - Battery (0x08/0x09), model (0x00), firmware (0x03), side double-tap (0x2F -> eraser toggle)
//   - Bridges control/hints to kernel sysctl kern.gaokun_pen_ctrl and prints live diag.
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int ack_code(uint8_t evt) {
    switch (evt) {
    case 0x2F: return 0x0B; case 0x70: return 0x00; case 0x71: return 0x01;
    case 0x72: return 0x02; case 0x73: return 0x0D; case 0x74: return 0x03;
    case 0x75: return 0x04; case 0x76: return 0x05; case 0x77: return 0x06;
    case 0x78: return 0x07; case 0x79: return 0x08; case 0x7B: return 0x0A;
    case 0x7C: return 0x0C; case 0x7F: return 0x09; default: return -1;
    }
}

static const uint8_t q7101[] = {0x07,0x00,0x02,0x00,0x01,0x71,0x11,0x00};
static const uint8_t q7701[] = {0x07,0x00,0x02,0x00,0x01,0x77,0x11,0x00};
static const uint8_t q0000[] = {0x07,0x00,0x02,0x00,0x01,0x00,0x11,0x00};
static const uint8_t q6500[] = {0x07,0x00,0x02,0x00,0x01,0x65,0x11,0x00};
static const uint8_t q6600[] = {0x09,0x00,0x02,0x00,0x00,0x66,0x11,0x00};
static const uint8_t q2e00[] = {0x07,0x00,0x02,0x00,0x01,0x2E,0x11,0x00};
static const uint8_t q1501[] = {0x07,0x00,0x02,0x00,0x01,0x15,0x11,0x01,0x01};
// Gaokun3 HPP3 pen timing parameters (TSAPrmt.dll "3333,3333,2e7,412,258,411a,0f,1")
static const uint8_t q7d01[40] = {
    0x07,0x01,0x02,0x00,0x01,0x7D,0x11,0x20,
    0x33,0x33,0x33,0x33,0xE7,0x02,0x12,0x04,
    0x58,0x02,0x1A,0x41,0x0F,0x01,0x01,
};

static bool kernel_update_ctrl(bool toggle_eraser, bool hint, int battery, int charging,
                               int set_flip_x, int set_flip_y, int set_hid, int set_palm) {
    struct PenCtrl {
        uint32_t version, flags;
        int32_t  battery;
        uint32_t charging, panelKind, reserved[3];
    } ctrl;
    size_t sz = sizeof(ctrl);
    if (sysctlbyname("kern.gaokun_pen_ctrl", &ctrl, &sz, NULL, 0) != 0 || sz != sizeof(ctrl))
        return false;
    if (toggle_eraser) ctrl.flags ^= (1u << 5);
    if (hint) ctrl.flags |= (1u << 6);
    if (set_flip_x >= 0) ctrl.flags = set_flip_x ? (ctrl.flags | (1u << 2)) : (ctrl.flags & ~(1u << 2));
    if (set_flip_y >= 0) ctrl.flags = set_flip_y ? (ctrl.flags | (1u << 3)) : (ctrl.flags & ~(1u << 3));
    if (set_hid >= 0) ctrl.flags = set_hid ? (ctrl.flags | (1u << 0)) : (ctrl.flags & ~(1u << 0));
    if (set_palm >= 0) ctrl.flags = set_palm ? (ctrl.flags | (1u << 1)) : (ctrl.flags & ~(1u << 1));
    if (battery >= 0) ctrl.battery = battery;
    if (charging >= 0) ctrl.charging = (uint32_t)charging;
    return sysctlbyname("kern.gaokun_pen_ctrl", NULL, NULL, &ctrl, sizeof(ctrl)) == 0;
}

static kern_return_t mcu_write(IOUSBInterfaceInterface300 **intf, UInt8 epOut, const uint8_t *buf, UInt32 len) {
    uint8_t tmp[64];
    if (len > sizeof(tmp)) return kIOReturnBadArgument;
    memcpy(tmp, buf, len);
    return (*intf)->WritePipeTO(intf, epOut, tmp, len, 200, 200);
}

static void mcu_send_d0_entry(IOUSBInterfaceInterface300 **intf, UInt8 epOut) {
    uint8_t p[28] = {0x09,0x00,0x02,0x00,0x00,0x06,0x11,0x14,0x00,0x14};
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t sec = ts.tv_sec;
    struct tm tm;
    localtime_r(&sec, &tm);
    uint16_t f[9] = {
        (uint16_t)(tm.tm_year + 1900), (uint16_t)(tm.tm_mon + 1), (uint16_t)tm.tm_mday,
        (uint16_t)tm.tm_hour, (uint16_t)tm.tm_min, (uint16_t)tm.tm_sec,
        (uint16_t)(ts.tv_nsec / 1000000), (uint16_t)tm.tm_wday,
        (uint16_t)(int16_t)(tm.tm_gmtoff / 60)
    };
    for (int k = 0; k < 9; ++k) {
        p[10 + 2 * k] = (uint8_t)(f[k] & 0xff);
        p[11 + 2 * k] = (uint8_t)(f[k] >> 8);
    }
    (void)mcu_write(intf, epOut, p, sizeof(p));
    (void)mcu_write(intf, epOut, q6600, sizeof(q6600));
}

static IOUSBInterfaceInterface300 **open_mcu(UInt8 *epOut, UInt8 *epIn) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostInterface");
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, m, &it) != kIOReturnSuccess) return NULL;
    io_service_t s;
    IOUSBInterfaceInterface300 **found = NULL;
    while (!found && (s = IOIteratorNext(it))) {
        int inum = -1, vid = 0, pid = 0;
        CFNumberRef r;
        if ((r = IORegistryEntryCreateCFProperty(s, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0))) { CFNumberGetValue(r, kCFNumberIntType, &inum); CFRelease(r); }
        if ((r = IORegistryEntryCreateCFProperty(s, CFSTR("idVendor"), kCFAllocatorDefault, 0))) { CFNumberGetValue(r, kCFNumberIntType, &vid); CFRelease(r); }
        if ((r = IORegistryEntryCreateCFProperty(s, CFSTR("idProduct"), kCFAllocatorDefault, 0))) { CFNumberGetValue(r, kCFNumberIntType, &pid); CFRelease(r); }
        if (vid == 0x12d1 && pid == 0x10b8 && inum == 1) {
            IOCFPlugInInterface **plug = NULL; SInt32 score = 0;
            if (IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score) == 0 && plug) {
                IOUSBInterfaceInterface300 **intf = NULL;
                (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&intf);
                (*plug)->Release(plug);
                if (intf && (*intf)->USBInterfaceOpen(intf) == 0) {
                    UInt8 n = 0;
                    (*intf)->GetNumEndpoints(intf, &n);
                    *epOut = *epIn = 0;
                    for (UInt8 e = 1; e <= n; ++e) {
                        UInt8 dir = 0, num = 0, xfer = 0, iv = 0; UInt16 mps = 0;
                        (*intf)->GetPipeProperties(intf, e, &dir, &num, &xfer, &mps, &iv);
                        if (dir == 0 && num == 2) *epOut = e;
                        if (dir == 1 && num == 5) *epIn = e;
                    }
                    if (*epOut && *epIn) found = intf;
                    else { (*intf)->USBInterfaceClose(intf); (*intf)->Release(intf); }
                } else if (intf) {
                    (*intf)->Release(intf);
                }
            }
        }
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return found;
}

static void print_diag(void) {
    struct {
        uint32_t version, state, icid, rawOutSel, pinMux[5];
        uint32_t hidReady, inRange, touching, eraser, lastPressure;
        int32_t  x, y, tiltX, tiltY;
        uint64_t frames, validPenFrames, hdrBad, reinits, rx0Pkts, pressurePkts, hidReports, palmBlocked;
        uint8_t  rawHdr[4];
        uint32_t ctrlFlags;
    } d;
    size_t sz = sizeof(d);
    if (sysctlbyname("kern.gaokun_pen_diag", &d, &sz, NULL, 0) != 0) {
        printf("kern.gaokun_pen_diag unavailable (boot with gk-pen=1)\n");
        return;
    }
    printf("GK3Pen diag: state=%u icid=0x%08x sel=0x%08x hidReady=%u ctrl=0x%x\n"
           "  pins=[%x,%x,%x,%x,%x] rawHdr=%02x %02x %02x %02x\n"
           "  frames=%llu penFrames=%llu hdrBad=%llu reinits=%llu\n"
           "  rx0=%llu pressPkts=%llu lastP=%u hidReports=%llu palmBlocked=%llu\n"
           "  inRange=%u touch=%u eraser=%u pos=(%d,%d) tilt=(%d,%d)\n",
           d.state, d.icid, d.rawOutSel, d.hidReady, d.ctrlFlags,
           d.pinMux[0], d.pinMux[1], d.pinMux[2], d.pinMux[3], d.pinMux[4],
           d.rawHdr[0], d.rawHdr[1], d.rawHdr[2], d.rawHdr[3],
           (unsigned long long)d.frames, (unsigned long long)d.validPenFrames,
           (unsigned long long)d.hdrBad, (unsigned long long)d.reinits,
           (unsigned long long)d.rx0Pkts, (unsigned long long)d.pressurePkts,
           d.lastPressure, (unsigned long long)d.hidReports, (unsigned long long)d.palmBlocked,
           d.inRange, d.touching, d.eraser, d.x, d.y, d.tiltX, d.tiltY);
}

int main(int argc, char **argv) {
    bool verbose = false, once = false;
    int flipX = -1, flipY = -1, hidEn = -1, palmEn = -1;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-v")) verbose = true;
        else if (!strcmp(argv[i], "--diag")) { print_diag(); return 0; }
        else if (!strcmp(argv[i], "--once")) once = true;
        else if (!strcmp(argv[i], "--flip-x") && i + 1 < argc) flipX = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--flip-y") && i + 1 < argc) flipY = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--hid") && i + 1 < argc) hidEn = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--palm") && i + 1 < argc) palmEn = atoi(argv[++i]);
    }
    if (flipX >= 0 || flipY >= 0 || hidEn >= 0 || palmEn >= 0) {
        bool ok = kernel_update_ctrl(false, false, -1, -1, flipX, flipY, hidEn, palmEn);
        printf("ctrl update: %s\n", ok ? "ok" : "failed");
        print_diag();
        return ok ? 0 : 1;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    setvbuf(stdout, NULL, _IOLBF, 0);

    while (!g_stop) {
        UInt8 epOut = 0, epIn = 0;
        IOUSBInterfaceInterface300 **intf = open_mcu(&epOut, &epIn);
        if (!intf) {
            if (once) { printf("12d1:10b8 IF#1 not found\n"); return 1; }
            sleep(2);
            continue;
        }
        printf("gk3pend-macos: opened 12d1:10b8 IF#1 (out=%u in=%u)\n", epOut, epIn);
        mcu_write(intf, epOut, q6500, sizeof(q6500));
        mcu_write(intf, epOut, q7101, sizeof(q7101));
        mcu_write(intf, epOut, q7701, sizeof(q7701));
        mcu_write(intf, epOut, q0000, sizeof(q0000));
        mcu_send_d0_entry(intf, epOut);

        bool seen77 = false;
        int64_t initSent = -10000, acceptAt = 0;
        int bat = -1, chg = -1;
        int idleRounds = 0;

        while (!g_stop) {
            int64_t t = now_ms();
            if (acceptAt && t >= acceptAt) {
                acceptAt = 0;
                kern_return_t kr = mcu_write(intf, epOut, q1501, sizeof(q1501));
                printf("gk3pend-macos: sent pairing accept 0x1501 kr=0x%x\n", kr);
            }
            uint8_t buf[64] = {};
            UInt32 sz = sizeof(buf);
            kern_return_t kr = (*intf)->ReadPipeTO(intf, epIn, buf, &sz, 500, 500);
            if (kr == kIOUSBTransactionTimeout) {
                if (once && ++idleRounds >= 4) break;
                continue;
            }
            if (kr != kIOReturnSuccess) {
                printf("gk3pend-macos: ReadPipe err 0x%x, reopening\n", kr);
                break;
            }
            idleRounds = 0;
            t = now_ms();
            // Locate valid 02 00 header frames inside packet (skip any leading pad).
            UInt32 off = 0;
            while (off + 8 <= sz) {
                if (!(buf[off] == 0x02 && buf[off + 1] == 0x00 &&
                      (buf[off + 2] == 0x07 || buf[off + 2] == 0x05 || buf[off + 2] == 0x09))) {
                    ++off;
                    continue;
                }
                const uint8_t *e = buf + off;
                const uint8_t dst = e[2], evt = e[5], len = e[7];
                if (off + 8 + len > sz) break;
                if (dst == 0x07) {
                    if (verbose) {
                        printf("pen evt=0x%02x len=%u val=%02x\n", evt, len, len ? e[8] : 0);
                    }
                    int ac = ack_code(evt);
                    if (ac >= 0) {
                        uint8_t ack[] = {0x07,0x01,0x02,0x00,0x01,0x80,0x11,0x20,(uint8_t)ac};
                        mcu_write(intf, epOut, ack, sizeof(ack));
                    }
                    if (evt == 0x12 && len) {
                        mcu_write(intf, epOut, q6500, sizeof(q6500));
                    } else if (evt == 0x77 && !seen77) {
                        seen77 = true;
                        mcu_write(intf, epOut, q7701, sizeof(q7701));
                        if (t - initSent >= 2000) {
                            kern_return_t wkr = mcu_write(intf, epOut, q7d01, sizeof(q7d01));
                            if (wkr == 0) initSent = t;
                            printf("gk3pend-macos: handshake 0x77 -> sent Gaokun3 0x7D01 init params (kr=0x%x)\n", wkr);
                        }
                    } else if ((evt == 0x71 && len >= 1 && e[8] == 1) || evt == 0x28) {
                        if (t - initSent >= 2000) {
                            kern_return_t wkr = mcu_write(intf, epOut, q7d01, sizeof(q7d01));
                            if (wkr == 0) initSent = t;
                            printf("gk3pend-macos: %s -> sent Gaokun3 0x7D01 init params (kr=0x%x)\n",
                                   evt == 0x28 ? "pen docked" : "pen connected", wkr);
                        }
                        kernel_update_ctrl(false, true, -1, -1, -1, -1, -1, -1);
                    } else if (evt == 0x71 && len >= 1 && e[8] == 0) {
                        printf("gk3pend-macos: pen disconnected\n");
                        initSent = -10000;
                    } else if (evt == 0x00 && len >= 4) {
                        uint32_t model = e[8] | ((uint32_t)e[9] << 8) | ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
                        printf("gk3pend-macos: pen model=0x%08x\n", model);
                    } else if (evt == 0x03 && len > 0) {
                        char fw[64];
                        int n = len < 63 ? len : 63;
                        memcpy(fw, e + 8, n); fw[n] = 0;
                        printf("gk3pend-macos: pen firmware=\"%s\"\n", fw);
                    } else if (evt == 0x08 && len >= 1) {
                        bat = e[8];
                        printf("gk3pend-macos: pen battery=%d%%\n", bat);
                        kernel_update_ctrl(false, true, bat, chg, -1, -1, -1, -1);
                    } else if (evt == 0x09 && len >= 1) {
                        chg = e[8] ? 1 : 0;
                        printf("gk3pend-macos: pen charging=%d\n", chg);
                        kernel_update_ctrl(false, true, bat, chg, -1, -1, -1, -1);
                    } else if (evt == 0x2F && len >= 1 && e[8] == 1) {
                        printf("gk3pend-macos: side double-tap -> toggle eraser\n");
                        kernel_update_ctrl(true, true, -1, -1, -1, -1, -1, -1);
                    } else if (evt == 0x15) {
                        printf("gk3pend-macos: pairing request received -> sending 0x2E, accepting in 1.5s\n");
                        mcu_write(intf, epOut, q2e00, sizeof(q2e00));
                        acceptAt = t + 1500;
                    } else if (evt == 0x29 || evt == 0x16) {
                        acceptAt = 0;
                        if (evt == 0x16 && len >= 1)
                            printf("gk3pend-macos: pairing result=%u\n", e[8]);
                    } else if (evt == 0x7B) {
                        // Pen picked up / active report -> wake kernel SPI20 out of idle!
                        kernel_update_ctrl(false, true, -1, -1, -1, -1, -1, -1);
                    }
                }
                off += 8 + len;
            }
        }
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        if (once) break;
        if (!g_stop) sleep(1);
    }
    return 0;
}
