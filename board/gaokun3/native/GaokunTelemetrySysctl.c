// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only O(1) BSD sysctl export (`hw.gaokun.telemetry`) for Gaokun3 measured telemetry.
// Kept separate from GaokunBacklightSysctl.c and compiled against BSD sysctl headers.
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/errno.h>

extern int gaokun_telemetry_read(char *text, size_t capacity);

// Pull this object out of libGaokunEntry alongside GaokunAppleSmc.
int gaokun_telemetry_sysctl_anchor(void);
int gaokun_telemetry_sysctl_anchor(void) { return 0; }

// Never return EAGAIN inside sysctl (XNU retries EAGAIN indefinitely).
static int gaokun_snapshot_out(struct sysctl_req *req, char *text, size_t capacity, int n) {
    if (n <= 0) return EBUSY;
    if ((size_t)n > capacity) return EOVERFLOW;
    return SYSCTL_OUT(req, text, (size_t)n);
}

SYSCTL_NODE(_hw, OID_AUTO, gaokun, CTLFLAG_RD | CTLFLAG_LOCKED, NULL,
            "Gaokun3 platform telemetry");

static int gaokun_telemetry_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[512]; // Sized above worst-case integer widths in formatTelemetrySnapshot + NUL.
    int n = gaokun_telemetry_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_hw_gaokun, OID_AUTO, telemetry, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_telemetry_sysctl, "A",
            "SC8280XP/Gaokun3 O(1) measured thermal, EC and SMC telemetry snapshot");
