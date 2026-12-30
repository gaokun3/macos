// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only BSD sysctl export (`kern.gaokun_llcc`) for SC8280XP Phase L1
// staged LLCC slice & Adreno 690 GBIF CX activation.
#include <stddef.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern int gaokun_llcc_read(char *out, size_t cap);

// Pull this object out of libGaokunEntry alongside GaokunLlcc.cpp.
int gaokun_llcc_sysctl_anchor(void);
int gaokun_llcc_sysctl_anchor(void) { return 0; }

#if defined(GK3_MAIN) && GK3_MAIN
static int gaokun_llcc_sysctl SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    char text[1024];
    int n = gaokun_llcc_read(text, sizeof(text));
    if (n <= 0) return EIO;
    return SYSCTL_OUT(req, text, (size_t)n);
}

SYSCTL_PROC(_kern, OID_AUTO, gaokun_llcc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_llcc_sysctl, "A",
            "SC8280XP LLCC slice & Adreno 690 GBIF CX status (gk-llcc)");
#endif
