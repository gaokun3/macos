// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stddef.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

extern int gaokun_fp_status(char *, size_t);
void gaokun_fp_sysctl_install(void);

static int fp_read SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    if (req->newptr) return EPERM;
    char buf[256];
    int n = gaokun_fp_status(buf, sizeof(buf));
    if (n < 0 || (size_t)n >= sizeof(buf)) return EIO;
    return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

// Dynamic OID: no startup registration on ordinary boots.
void gaokun_fp_sysctl_install(void) {
    static struct sysctl_oid oid = SYSCTL_STRUCT_INIT(_kern, OID_AUTO, gaokun_fp,
        CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, fp_read, "A",
        "Gaokun3 Goodix transport status");
    sysctl_register_oid(&oid);
}
