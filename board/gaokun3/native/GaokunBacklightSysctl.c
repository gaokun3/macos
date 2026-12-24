// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Adapted from UniXNU-gts8wifi 61fc580 package/Gts8BacklightSysctl.c.
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/errno.h>

extern int gaokun_backlight_get_percent(void);
extern int gaokun_backlight_set_percent(int percent);

// Pull this member out of libGaokunEntry alongside the board driver.
int gaokun_backlight_sysctl_anchor(void);
int gaokun_backlight_sysctl_anchor(void) { return 0; }

static int gaokun_bright_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = gaokun_backlight_get_percent(), changed = 0;
    const int error = sysctl_io_number(req, value, sizeof value, &value, &changed);
    if (error || !changed) return error;
    if (value < 0 || value > 100) return EINVAL;
    return gaokun_backlight_set_percent(value) ? ENODEV : 0;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_bright, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_bright_sysctl, "I",
            "Last completed backlight percent (-1 unknown, 0 dimmest, 100 full)");

#if GK3_MAIN
// Same root-only interface as brightness. Hardware stays on the SPI worker.
extern unsigned gaokun_runtime_hz(void);
extern int gaokun_request_hz(unsigned);
static int gaokun_hz_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value=(int)gaokun_runtime_hz(), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=60 && value!=120) return EINVAL;
    return gaokun_request_hz((unsigned)value)?0:EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_hz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_hz_sysctl, "I",
            "Applied panel Hz, 0 unavailable. Request 60 or 120 on the next idle SPI scan.");

extern int gaokun_pt_request(int value);
static int gaokun_pt_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value=0, changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if(error||!changed)return error;
    if(value!=1)return EINVAL;
    return gaokun_pt_request(value)==0?0:EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pt, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pt_sysctl, "I", "M0 diagnostic: write 1 to make one later submission switch the CP to the kernel table");

extern int gaokun_present_seconds(void);
// sheng 608c3a2 BootDiagExport.c uses fixed CTLTYPE_STRING snapshots.
// No MMIO here. Only the serialized display worker can advance the counts.
extern int gaokun_cadence_read(char *, size_t);
extern int gaokun_pace_read(char *, size_t);
static int gaokun_pace_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    char text[768];
    int n=gaokun_pace_read(text,sizeof(text));
    return n>0 ? SYSCTL_OUT(req,text,n) : EAGAIN;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pace_sysctl, "A", "A690 bounded submit handoff counters");
static int gaokun_cadence_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if(req->newptr)return EPERM;
    char text[192];
    int n=gaokun_cadence_read(text,sizeof(text));
    if(n<=0 || (size_t)n>sizeof(text))return EAGAIN;
    return SYSCTL_OUT(req,text,(size_t)n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_cadence, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_cadence_sysctl, "A",
            "Confirmed DPU flip observation intervals, 1-6 and 7+ VBlanks");
extern int gaokun_present_try(unsigned seconds);
static int gaokun_present_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value=gaokun_present_seconds(),changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed)return error;
    if (value<0 || value>90)return EINVAL;
    return gaokun_present_try((unsigned)value)?0:EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_present, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_present_sysctl, "I",
            "Seconds left for verified WindowServer post-submit trial (0 stops, max 90)");

// NativeMetal 24d15979 nm_v2_ca_panel_hz reads this 32-bit value to
// stop applying the boot-time early wakeup phase after a live mode change.
// Follow caihong d573282f pad_panel_hz's applied-rate read. Pending requests
// stay private to the SPI worker. Only kern.gaokun_hz accepts writes.
static int gaokun_panel_hz_read SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = (int)gaokun_runtime_hz(), changed = 0;
    if (req->newptr) return EPERM;
    return sysctl_io_number(req, value, sizeof value, &value, &changed);
}
SYSCTL_PROC(_hw, OID_AUTO, unixnu_panel_hz, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_panel_hz_read, "I",
            "Last applied refresh rate in Hz for NativeMetal, 0 if unavailable");
#endif
