# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay GaokunCover's synchronous hub resume with a scripted control endpoint."""

from pathlib import Path
import subprocess
import tempfile
import unittest

DRIVER = Path(__file__).resolve().parents[1] / "board/gaokun3/native/GaokunCover.cpp"

MOCK = r"""
#include <cassert>
#include <cstdint>
#include <cstring>

#define OSDynamicCast(T, x) dynamic_cast<T *>(x)
#define OSSafeReleaseNULL(x) do { if (x) (x)->release(); (x)=nullptr; } while (0)
constexpr int kIOReturnSuccess = 0;
namespace StandardUSB {
struct DeviceRequest { uint8_t bmRequestType, bRequest; uint16_t wValue, wIndex, wLength; };
}
struct OSObject {
    virtual ~OSObject() = default;
    int refs = 1;
    void retain() { ++refs; }
    void release() { assert(refs > 1); --refs; }
};
struct OSData : OSObject {
    uint32_t port = 4;
    unsigned getLength() { return sizeof(port); }
    void *getBytesNoCopy() { return &port; }
};
struct IOService : OSObject {
    IOService *parent = nullptr;
    bool inactive = false;
    OSData number;
    IOService *getProvider() { return parent; }
    bool isInactive() { return inactive; }
    OSObject *copyProperty(const char *key) {
        assert(!strcmp(key,"usb-port-number"));
        number.retain();
        return &number;
    }
};
enum Scenario { Fast, Slow, Reenter, Reject, Detached, Replacement, ShortRead, USB2 };
static Scenario scenario;
static unsigned elapsed;
static void IOSleep(unsigned ms) { elapsed += ms; }
static void IOLog(const char *, ...) {}
struct IOUSBHostDevice : IOService {
    unsigned resumes = 0, reads = 0;
    int deviceRequest(IOService *, StandardUSB::DeviceRequest &r, void *data, uint32_t &n, uint32_t) {
        assert(r.wIndex == 4);
        if (r.bmRequestType == 0x23) {
            assert(!data && !r.wLength);
            assert(r.bRequest == (scenario == USB2 ? 1 : 3));
            assert(r.wValue == (scenario == USB2 ? 2 : 5));
            ++resumes;
            return scenario == Reject && resumes == 2 ? -1 : 0;
        }
        assert(r.bmRequestType == 0xa3 && r.bRequest == 0 && r.wLength == 4);
        auto *b = static_cast<uint8_t *>(data);
        unsigned state = scenario == USB2 ? 0x507 : 0x263;
        ++reads;
        if (reads > 1) {
            if (scenario == Fast || (scenario == Slow && elapsed >= 40)) state = 0x203;
            if (scenario == USB2) state = 0x503;
            if (scenario == Detached) state = 0x200;
        }
        b[0] = uint8_t(state); b[1] = uint8_t(state >> 8);
        b[2] = uint8_t(scenario == Replacement && reads > 1); b[3] = 0;
        n = (scenario == ShortRead && reads > 1) ? 2 : 4;
        return 0;
    }
};
static uint32_t hubPropU32(IOService *s, const char *k) {
    if (!strcmp(k,"bDeviceClass")) return 9;
    if (!strcmp(k,"kUSBCurrentConfiguration")) return 1;
    if (!strcmp(k,"bDeviceProtocol")) return scenario == USB2 ? 2 : 3;
    if (!strcmp(k,"bcdUSB")) return scenario == USB2 ? 0x210 : 0x310;
    assert(!strcmp(k,"locationID"));
    const unsigned root = scenario == USB2 ? 0x01100000u : 0x01200000u;
    return dynamic_cast<IOUSBHostDevice *>(s) ? root : root | 0x40000u;
}
"""

CASES = r"""
static void check(Scenario s, HubWakeResult result, unsigned ms, unsigned writes) {
    IOService port,driver;
    IOUSBHostDevice hub;
    port.parent = &driver;
    driver.parent = &hub;
    scenario = s;
    elapsed = 0;
    assert(gaokunHubResumeWake(&port) == result);
    assert(elapsed == ms && hub.resumes == writes);
    assert(port.refs == 1 && port.number.refs == 1 && driver.refs == 1 && hub.refs == 1);
}
int main() {
    using R = HubWakeResult;
    check(Fast, R::Resumed, 2, 1);
    check(USB2, R::Resumed, 25, 1);
    check(Slow, R::Resumed, 40, 1);
    check(Reenter, R::Passthrough, 40, 2);
    check(Reject, R::NotReady, 40, 2);
    check(Detached, R::Gone, 2, 1);
    check(Replacement, R::Gone, 2, 1);
    check(ShortRead, R::NotReady, 2, 1);
}
"""


class TestHubResume(unittest.TestCase):
    def test_fast_slow_and_interrupted_resume(self):
        text = DRIVER.read_text()
        start = text.index("constexpr bool hubPortSuspended(")
        end = text.index("\n}\n}", text.index("HubWakeResult gaokunHubResumeWake(", start)) + 2
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "resume.cpp"
            src.write_text(MOCK + text[start:end] + CASES)
            exe = Path(tmp) / "resume"
            subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                str(src), "-o", str(exe),
            ], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
