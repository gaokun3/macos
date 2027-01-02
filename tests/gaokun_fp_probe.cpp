// SPDX-License-Identifier: BSD-2-Clause-Patent
// xcrun clang++ -std=c++17 -framework IOKit -framework CoreFoundation tests/gaokun_fp_probe.cpp -o gaokun_fp_test
#define __STDC_WANT_LIB_EXT1__ 1
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../board/gaokun3/native/GaokunFpAbi.h"

namespace {
using namespace gkfp;
bool call(io_connect_t c, Method op, uint64_t *event = nullptr, Frame *image = nullptr) {
    uint32_t count = event ? 1 : 0;
    size_t size = image ? sizeof(*image) : 0;
    auto rc = IOConnectCallMethod(c, op, nullptr, 0, nullptr, 0, event, &count, image, &size);
    if (rc || count != (event ? 1u : 0u) || size != (image ? sizeof(*image) : 0)) {
        fprintf(stderr, "method %u failed (0x%x, count=%u bytes=%zu). Check sysctl kern.gaokun_fp\n",
                unsigned(op), unsigned(rc), count, size);
        return false;
    }
    return true;
}

bool waitFinger(io_connect_t c, bool up) {
    if (!call(c, up ? ArmUp : ArmDown)) return false;
    puts(up ? "Lift your finger." : "Place a finger on the sensor and hold it.");
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 15000000000ull;
    while (clock_gettime_nsec_np(CLOCK_MONOTONIC) < deadline) {
        uint64_t event = 0;
        if (!call(c, Poll, &event)) return false;
        if (event) return event == (up ? 2u : 1u);
        usleep(25000);
    }
    fprintf(stderr, "FDT timeout\n");
    return false;
}

bool report(const Frame &f, const char *path) {
    unsigned lo = 4095, hi = 0, clipped = 0;
    double sum = 0, squares = 0;
    for (unsigned v : f.sample) {
        if (v > 4095) return false;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        clipped += v == 0 || v == 4095;
        sum += v;
        squares += v*v;
    }
    constexpr unsigned pixels = width * height;
    const double mean = sum / pixels;
    printf("%ux%u 12-bit min=%u max=%u mean=%.1f stddev=%.1f clipped=%.2f%%\n",
           width, height, lo, hi, mean, sqrt(squares/pixels - mean*mean), 100.*clipped/pixels);
    if (hi == lo) {
        fprintf(stderr, "Flat frame\n");
        return false;
    }
    if (!path) return true;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) { perror(path); return false; }
    // PGM with maxval >255 uses big-endian 16-bit samples.
    unsigned char data[sizeof(f)];
    for (unsigned i = 0; i < pixels; ++i) {
        data[2*i] = f.sample[i] >> 8;
        data[2*i+1] = f.sample[i] & 255;
    }
    bool ok = dprintf(fd, "P5\n%u %u\n4095\n", width, height) > 0 &&
              write(fd, data, sizeof(data)) == ssize_t(sizeof(data));
    memset_s(data, sizeof(data), 0, sizeof(data));
    if (close(fd) || !ok) {
        fprintf(stderr, "PGM write failed\n");
        return false;
    }
    return true;
}
} // namespace

int main(int argc, char **argv) {
    if (argc != 1 && (argc != 3 || strcmp(argv[1], "--pgm"))) {
        fprintf(stderr, "usage: gaokun_fp_test [--pgm NEW_FILE]\n");
        return 2;
    }
    auto svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GaokunFingerprint"));
    if (!svc) { fprintf(stderr, "GaokunFingerprint missing. Check gk-fp=1\n"); return 1; }
    io_connect_t c = IO_OBJECT_NULL;
    auto rc = IOServiceOpen(svc, mach_task_self(), 0, &c);
    IOObjectRelease(svc);
    if (rc) { fprintf(stderr, "Open failed (0x%x). Root and exclusive access required\n", unsigned(rc)); return 1; }
    gkfp::Frame frame{};
    puts("Keep the sensor clear during INIT.");
    bool ok = call(c, gkfp::Init) && waitFinger(c, false) && call(c, gkfp::Capture, nullptr, &frame)
              && waitFinger(c, true);
    // Close also shuts down on early error, timeout or process exit.
    if (ok) ok = call(c, gkfp::Shutdown);
    if (IOServiceClose(c)) ok = false;
    if (ok) ok = report(frame, argc == 3 ? argv[2] : nullptr);
    memset_s(&frame, sizeof(frame), 0, sizeof(frame));
    return ok ? 0 : 1;
}
