// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included inside the pinned Gts8WifiStack.cpp platform adapter.
#include "GaokunWifiBoot.h"
extern "C" void gaokun_wifi_power_ready(void);
extern "C" int gaokun_ath_file(const char *, const uint8_t **, size_t *);
extern "C" bool gaokun_ath_healthy(void);
extern "C" void gaokun_ath_report(unsigned, int, unsigned, unsigned, unsigned, unsigned, unsigned);
extern "C" bool gaokun_ath_bind(const uint8_t *);
extern "C" void gaokun_ath_fail(int);
bool cfgValid(uint32_t off, int size) {
    return (size == 1 || size == 2 || size == 4) && off < 4096 &&
        !(off & (unsigned(size)-1)) && gaokun_ath_healthy();
}
void logLine(int, const char *) {} // no Linux log containing device IDs or keys
void halt() {
    gaokun_ath_fail(EIO);
    for (;;) IOSleep(10000);
}
void poll() {
    if (!gaokun_ath_healthy()) halt();
    nw_wifi_irq_mode(false);
    nw_wifi_poll();
}
