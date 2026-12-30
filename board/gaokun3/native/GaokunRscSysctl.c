// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated BSD sysctl exports for SC8280XP RPMh DRV2 GaokunRscVoter,
// step-gated Uncore unlock mask, and orphan GCC GDSC inspection.
// Kept separate from GaokunBacklightSysctl.c and GaokunTelemetrySysctl.c
// so parallel power tracks have zero file overlap.
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <sys/errno.h>

extern int gaokun_rsc_read(char *text, size_t capacity);
extern unsigned gaokun_uncore_mask_get(void);
extern int gaokun_uncore_mask_set(unsigned mask);
extern int gaokun_gdsc_read(char *text, size_t capacity);

// Pull this object out of libGaokunEntry alongside GaokunVideo.
int gaokun_rsc_sysctl_anchor(void);
int gaokun_rsc_sysctl_anchor(void) { return 0; }

// Never return EAGAIN inside sysctl (XNU retries EAGAIN indefinitely).
static int gaokun_rsc_snapshot_out(struct sysctl_req *req, char *text, size_t capacity, int n) {
    if (n <= 0) return EBUSY;
    if ((size_t)n > capacity) return EOVERFLOW;
    return SYSCTL_OUT(req, text, (size_t)n);
}

static int gaokun_rsc_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[512];
    int n = gaokun_rsc_read(text, sizeof(text));
    return gaokun_rsc_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_rsc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_rsc_sysctl, "A",
            "SC8280XP RPMh DRV2 GaokunRscVoter committed rails, refcounts, and TCS counters");

static int gaokun_uncore_mask_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr && kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value = (int)gaokun_uncore_mask_get(), changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (value < 0 || value > 0x1f) return EINVAL;
    const int rc = gaokun_uncore_mask_set((unsigned)value);
    return rc == 0 ? 0 : (rc == -ENODEV ? ENODEV : EIO);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_uncore_mask, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_uncore_mask_sysctl, "I",
            "Root-only stepped Uncore unlock mask: bit0=MMCX, bit1=MC0/SH0, bit2=CX/SN, bit3=MX, bit4=orphanGDSC (0..0x1f)");

static int gaokun_gdsc_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[512];
    int n = gaokun_gdsc_read(text, sizeof(text));
    return gaokun_rsc_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_gdsc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_gdsc_sysctl, "A",
            "SC8280XP orphan GCC GDSC probe/collapse status (ufs_card, ufs_phy, emac_0, emac_1)");
