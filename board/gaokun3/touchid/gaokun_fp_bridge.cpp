// SPDX-License-Identifier: LGPL-2.1-or-later
// Local GDIX5125 enrollment and comparison. No system authentication side effects.
#include "gaokun_store.h"
#include "gaokun_capture.h"
#include <IOKit/IOKitLib.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

namespace {
using namespace gkfp;
static_assert(width == GK_WIDTH && height == GK_HEIGHT);
volatile sig_atomic_t interrupted;
void interrupt(int) { interrupted = 1; }

struct Device {
    io_connect_t port = IO_OBJECT_NULL;
    Frame base{}, raw{};
    Gaokun3Frame normalized{};

    ~Device() {
        if (port) IOServiceClose(port);
        gk_erase(&base, sizeof base);
        gk_erase(&raw, sizeof raw);
        gk_erase(&normalized, sizeof normalized);
    }

    bool open() {
        auto svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                             IOServiceMatching("GaokunFingerprint"));
        if (!svc) return false;
        auto rc = IOServiceOpen(svc, mach_task_self(), 0, &port);
        IOObjectRelease(svc);
        return !rc;
    }

    bool call(Method op, Frame *frame = nullptr, uint64_t *event = nullptr) {
        uint32_t count = event ? 1 : 0;
        size_t bytes = frame ? sizeof *frame : 0;
        auto rc = IOConnectCallMethod(port, op, nullptr, 0, nullptr, 0, event, &count, frame, &bytes);
        if (!rc && count == (event ? 1u : 0u) && bytes == (frame ? sizeof *frame : 0u))
            return true;
        fprintf(stderr, "IOKit selector %u failed (0x%x). Check kern.gaokun_fp.\n",
                unsigned(op), unsigned(rc));
        return false;
    }

    bool cancelled() const { return interrupted != 0; }
    uint64_t nowMs() const { return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000; }
    void idle() const { usleep(25000); }
    void prompt(bool up) const {
        puts(up ? "Lift your finger." : "Place a finger and hold.");
    }

    bool start() {
        puts("Keep the sensor clear for INIT and baseline.");
        return call(Init) && call(Baseline, &base);
    }

    bool press() {
        gk_erase(&normalized, sizeof normalized);
        bool complete = capturePress(*this, raw);
        bool valid = complete && gk_decode(raw.sample, base.sample, &normalized);
        gk_erase(&raw, sizeof raw);
        if (!complete) return false;
        if (!valid) puts("Poor contact or invalid baseline.");
        return !interrupted;
    }
};

struct Gallery {
    GkTemplate slots[GK_SLOTS];
    ~Gallery() { gk_erase(slots, sizeof slots); }
};

int run(const char *action, uint32_t uid, unsigned slot) {
    Device sensor;
    if (!sensor.open()) {
        fputs("GaokunFingerprint unavailable. Check gk-fp=1 and exclusive access.\n", stderr);
        return 1;
    }
    if (!strcmp(action, "exercise")) {
        if (!sensor.start() || !sensor.call(ArmDown) || !sensor.call(Cancel)) return 1;
        for (unsigned i = 1; i <= 15; ++i) {
            if (!sensor.press()) return 1;
            printf("%u/15 quality=%s\n", i, sensor.normalized.width ? "ok" : "retry");
        }
        return sensor.call(Shutdown) ? 0 : 1;
    }
    bool enroll = !strcmp(action, "enroll");
    GkStore store;
    if (!store.start(uid, enroll)) {
        fputs("Cannot open template directory or key. Check ownership, mode and lock.\n", stderr);
        return 1;
    }
    if (!strcmp(action, "delete")) return store.remove(slot) ? 0 : 1;

    static Gallery db{};
    if (!store.load(db.slots)) {
        fputs("Template read or integrity check failed.\n", stderr);
        return 1;
    }
    if (enroll && db.slots[slot-1].count) {
        fputs("Slot occupied. Choose a free slot.\n", stderr);
        return 1;
    }
    if (!sensor.start()) return 1;
    if (!enroll) {
        if (!sensor.press() || !sensor.call(Shutdown) || interrupted) return 1;
        unsigned found = gk_identify(db.slots, &sensor.normalized);
        if (!found) { puts("No unique match."); return 3; }
        printf("Local match, slot %u.\n", found);
        return 0;
    }
    GkTemplate &pending = db.slots[slot-1];
    for (unsigned i = 0; i < 60 && pending.count < GK_STEPS; ++i) {
        if (!sensor.press()) return 1;
        if (!gk_append(&pending, &sensor.normalized)) {
            puts("Retry with a different placement and full contact.");
            continue;
        }
        printf("%u/%u accepted. Vary the angle or position.\n", pending.count, GK_STEPS);
    }
    if (!sensor.call(Shutdown) || pending.count != GK_STEPS || interrupted) return 1;
    if (!store.add(slot, pending)) return 1;
    printf("Saved local template in slot %u.\n", slot);
    return 0;
}
} // namespace

int main(int argc, char **argv) {
    if (geteuid()) { fputs("Run as root.\n", stderr); return 1; }
    signal(SIGINT, interrupt);
    signal(SIGTERM, interrupt);
    if (argc == 2 && !strcmp(argv[1], "exercise")) return run(argv[1], 0, 0);
    if (argc == 3 || argc == 4) {
        char *end;
        unsigned long uid = strtoul(argv[2], &end, 10);
        if (argv[2][0] >= '1' && argv[2][0] <= '9' && !*end && uid < UINT32_MAX) {
            if (argc == 3 && !strcmp(argv[1], "identify")) return run(argv[1], uid, 0);
            if (argc == 4 && (!strcmp(argv[1], "enroll") || !strcmp(argv[1], "delete")) &&
                strlen(argv[3]) == 1 && argv[3][0] >= '1' && argv[3][0] <= '0' + GK_SLOTS)
                return run(argv[1], uid, argv[3][0] - '0');
        }
    }
    fputs("usage: gaokun-fp exercise | identify UID | enroll UID SLOT | delete UID SLOT\n", stderr);
    return 2;
}
