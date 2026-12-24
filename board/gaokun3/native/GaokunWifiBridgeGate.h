// SPDX-License-Identifier: BSD-2-Clause-Patent
// The original W3 image keeps its own layout. Only the explicit retained
// transport can service QMI. The old -scan switch stays rejected.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gaokun::wifi_bridge {

inline bool requested(bool present, unsigned value) {
    return present && value != 0U;
}

inline bool valueInvalid(unsigned value) { return value > 1U; }

inline bool refuse(bool w3Mode, bool qmiPresent, unsigned qmiValue,
                   bool scanPresent, unsigned scanValue, unsigned ipcr=0,
                   unsigned tail=0, unsigned paging=0, unsigned w5=0, unsigned w6=0) {
    // No expanded data range for firmware-only, scan, join or key tests.
    if(tail>3 || (tail==3 && (w5!=1 || w6!=4)))return true;
    if(w5 && (w5!=1 || (tail!=2 && tail!=3) || !w3Mode || ipcr!=1 || !qmiPresent || qmiValue!=1 || paging))return true;
    if (tail == 2 && (!w3Mode || ipcr != 1 || !qmiPresent || qmiValue != 1 || paging)) return true;
    if(ipcr && (!w3Mode || ipcr!=1 || (tail!=1 && tail!=2 && tail!=3) || paging))return true;
    return w3Mode && (requested(scanPresent,scanValue) ||
                      (requested(qmiPresent,qmiValue) && (!ipcr || valueInvalid(qmiValue))));
}

// Fixed bounded row; no address, register, SID, packet or device identity.
inline void formatRefusal(char *row, size_t size, unsigned qmiValue,
                          unsigned scanValue) {
    if (!row || !size) return;
    row[0] = '\0';
    char buf[112];
    size_t used = 0;
    auto put = [&](const char *s) {
        while (*s && used + 1U < sizeof(buf)) buf[used++] = *s++;
    };
    auto putU = [&](unsigned v) {
        char d[11]; int k = 0;
        if (!v) d[k++] = '0';
        while (v) { d[k++] = char('0' + (v % 10U)); v /= 10U; }
        while (k && used + 1U < sizeof(buf)) buf[used++] = d[--k];
    };
    put("W4 end=refused qmi="); putU(qmiValue);
    put(" scan="); putU(scanValue);
    put(" reason=no-audited-transport");
    buf[used] = '\0';
    const size_t copy = used < size - 1U ? used : size - 1U;
    for (size_t i = 0; i < copy; ++i) row[i] = buf[i];
    row[copy] = '\0';
}

} // namespace gaokun::wifi_bridge
