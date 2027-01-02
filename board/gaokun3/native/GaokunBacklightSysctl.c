// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Adapted from UniXNU-gts8wifi 61fc580 package/Gts8BacklightSysctl.c.
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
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
__attribute__((weak)) void gaokun_drr_set_manual_lock(unsigned hz) { (void)hz; }
static int gaokun_hz_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value=(int)gaokun_runtime_hz(), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=60 && value!=120) return EINVAL;
    if (!gaokun_request_hz((unsigned)value)) return EBUSY;
    gaokun_drr_set_manual_lock((unsigned)value);
    return 0;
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
// XNU retries EAGAIN inside sysctl. A disabled or busy snapshot must return
// to the reader even when the counters cannot advance.
static int gaokun_snapshot_out(struct sysctl_req *req, char *text, size_t capacity, int n) {
    if (n <= 0) return EBUSY;
    if ((size_t)n > capacity) return EOVERFLOW;
    return SYSCTL_OUT(req, text, (size_t)n);
}

extern int gaokun_cadence_read(char *, size_t);
extern int gaokun_pace_read(char *, size_t);
static int gaokun_pace_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if(req->newptr)return EPERM;
    char text[1280]; // All optional groups with full-width counters, including NUL.
    int n=gaokun_pace_read(text,sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pace_sysctl, "A", "A690 bounded submit handoff counters");
static int gaokun_cadence_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if(req->newptr)return EPERM;
    char text[512]; // Cadence, handoff and manifest fields use at most 482 bytes plus NUL.
    int n=gaokun_cadence_read(text,sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_cadence, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_cadence_sysctl, "A",
            "Confirmed DPU flip observation intervals, 1-6 and 7+ VBlanks");
extern int gaokun_dcvs_read(char *, size_t);
static int gaokun_dcvs_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if(req->newptr)return EPERM;
    char text[512];
    int n=gaokun_dcvs_read(text,sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dcvs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_dcvs_sysctl, "A",
            "A690 DCVS votes, last GMU ACK, telemetry and thermal guard");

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

extern unsigned gaokun_guard_us(void);
extern int gaokun_guard_try(unsigned);
static int gaokun_guard_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value=(int)gaokun_guard_us(),changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if(error || !changed)return error;
    return gaokun_guard_try((unsigned)value)?0:EINVAL;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_guard_us, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_guard_sysctl, "I",
            "Maximum delay in us for a following submit on the 120 Hz gkh=7 path (0 stops)");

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

extern int gaokun_video_info_read(char *, size_t, int);
extern int gaokun_video_probe_now(unsigned);
static int gaokun_video_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[1824];
    int n = gaokun_video_info_read(text, sizeof(text), kauth_cred_getuid(kauth_cred_get()) == 0);
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_video_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_video_info_sysctl, "A",
            "SC8280XP Iris/VPU2 V1 read-only clock/GDSC/SMMU probe snapshot");

static int gaokun_video_probe_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = 0, changed = 0;
    const int error = sysctl_io_number(req, value, sizeof value, &value, &changed);
    if (error || !changed) return error;
    if (value != 1) return EINVAL;
    return gaokun_video_probe_now((unsigned)value) == 0 ? 0 : EIO;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_video_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_video_probe_sysctl, "I",
            "Write 1 to run strictly read-only SC8280XP VPU2 V1 hardware snapshot");

#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
extern int gaokun_video_arp_try(unsigned);
static int gaokun_video_arp_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=0,changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value<1 || value>5) return EINVAL;
    return gaokun_video_arp_try((unsigned)value)==0 ? 0 : EIO;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_video_arp, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_video_arp_sysctl, "I", "Iris trial (1 ownership, 2 read-only CB15 survey, 3 quiescent map after survey, 4 empty H.264 encoder, 5 synthetic frame)");
extern unsigned gaokun_avc_fixture(const uint8_t **);
static int gaokun_avc_sample_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    const uint8_t *bytes = NULL;
    unsigned length = gaokun_avc_fixture(&bytes);
    if (!length || !bytes || length>16384) return ENOENT;
    return SYSCTL_OUT(req,bytes,length);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_avc_sample, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_avc_sample_sysctl, "S", "Completed synthetic AVC frame only");
#endif
extern int gaokun_video_power_now(unsigned);
static int gaokun_video_power_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = 0, changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
#if GK3_IRIS_VT
    if (value < 2 || value > 16) return EINVAL;
#else
    if (value < 2 || value > 15) return EINVAL;
#endif
    return gaokun_video_power_now((unsigned)value) == 0 ? 0 : EIO;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_video_power, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_video_power_sysctl, "I",
            "Root-only Iris test. 2 VIDEOCC, 3 VPU2, 4 UC mapping, 5 boot, 6 decoder sessions, 7-9 single and 10-12 four frames, 13-15 warm reopen H.264, HEVC, Main10.");

#if GK3_IRIS_VT
extern int gaokun_vt_boot_read(void);
static int gaokun_vt_boot_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    int value=gaokun_vt_boot_read(),changed=0;
    return sysctl_io_number(req,value,sizeof value,&value,&changed);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_vt_boot, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_vt_boot_sysctl, "I",
            "Iris auto startup: 0 inactive, 1 starting, 2 registered, negative error.");

#ifdef GK3_IRIS_AVC
extern int gaokun_avc_info_read(char *,size_t);
static int gaokun_avc_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[512];
    const int n=gaokun_avc_info_read(text,sizeof(text));
    return gaokun_snapshot_out(req,text,sizeof(text),n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_avc_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_avc_info_sysctl, "A", "Aggregate H.264/HEVC encoder counts, no user data");
#endif
extern int gaokun_vt_info_read(char *,size_t);
static int gaokun_vt_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[512];
    const int n=gaokun_vt_info_read(text,sizeof(text));
    return gaokun_snapshot_out(req,text,sizeof(text),n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_vt_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_vt_info_sysctl, "A", "Aggregate counters of the optional decoder host.");

extern int gaokun_video_dvfs_read(char *,size_t);
static int gaokun_video_dvfs_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[256];
    const int n=gaokun_video_dvfs_read(text,sizeof(text));
    return gaokun_snapshot_out(req,text,sizeof(text),n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_video_dvfs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_video_dvfs_sysctl, "A",
            "SC8280XP Iris VPU2 VideoCC OPP scaling and media-burst warm-up counters.");
#endif

extern int gaokun_adsp_info_read(char *, size_t);
extern int gaokun_adsp_probe_now(unsigned);
static int gaokun_adsp_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[1536];
    int n = gaokun_adsp_info_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_adsp_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_adsp_info_sysctl, "A",
            "SC8280XP ADSP SMEM + GLINK adsp_apps attach-only status");

static int gaokun_adsp_probe_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = 0, changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (value < 1 || value > 13) return EINVAL;
    int rc = gaokun_adsp_probe_now((unsigned)value);
    return rc == 0 ? 0 : (rc < 0 ? -rc : EIO);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_adsp_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_adsp_probe_sysctl, "I",
            "Root-only ADSP attach-only probe: 1 read-only SMEM survey, 2 GLINK adsp_apps + SPF, 3 PRM vote/release, 4 VA/WSA readback, 5 WSA clocks only, 6 silent playback graph, 7 read-only Q6APM route, 8 map/unmap, 9 enumerate, 10 muted WSA setup, 11 silent PCM, 12 L/R, 13 publish HAL");

extern int gaokun_slpi_info_read(char *, size_t);
static int gaokun_slpi_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[768];
    int n = gaokun_slpi_info_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_slpi_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_slpi_info_sysctl, "A",
            "SC8280XP SLPI attach-only SMEM/GLINK/QRTR/FastRPC/ALS diagnostic status");

extern int gaokun_cdsp_info_read(char *, size_t);
extern int gaokun_cdsp_probe_now(unsigned);
static int gaokun_cdsp_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[768];
    int n = gaokun_cdsp_info_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_cdsp_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_cdsp_info_sysctl, "A",
            "SC8280XP CDSP0 (nsp0) attach-only SMEM/GLINK/FastRPC/SMMU diagnostic status");

static int gaokun_cdsp_probe_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = 0, changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    if (value < 1 || value > 4) return EINVAL;
    int rc = gaokun_cdsp_probe_now((unsigned)value);
    return rc == 0 ? 0 : (rc < 0 ? -rc : EIO);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_cdsp_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_cdsp_probe_sysctl, "I",
            "Root-only CDSP0 attach-only probe: 1 SMEM/SMP2P, 2 GLINK fastrpcglink-apps-dsp, 3 Root PD INIT_ATTACH+GET_DSP_INFO+RELEASE, 4 Reverse-VFS/SMMU readiness");

extern uint32_t gaokun_pm_p0_mask(void);
extern int gaokun_pm_p0_set_mask(uint32_t);
extern uint32_t gaokun_pm_p0_usb_idle_ms(void);
extern int gaokun_pm_p0_set_usb_idle_ms(uint32_t);
extern int gaokun_pm_p0_info_read(char *, size_t);

static int gaokun_pm_mask_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr && kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value = (int)gaokun_pm_p0_mask(), changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (value < 0 || value > 0x3F) return EINVAL;
    return gaokun_pm_p0_set_mask((uint32_t)value);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pm_mask, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pm_mask_sysctl, "I",
            "Power P0-A bitmask (0x01 usb-empty, 0x02 usb-idle, 0x04 usb-nou3, 0x08 wifi-fb, 0x10 epss-q, 0x20 nvme-idle; default 0x3f)");

static int gaokun_pm_usb_ms_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr && kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value = (int)gaokun_pm_p0_usb_idle_ms(), changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (value < 2 || value > 50) return EINVAL;
    return gaokun_pm_p0_set_usb_idle_ms((uint32_t)value);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pm_usb_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pm_usb_ms_sysctl, "I",
            "Power P0-A2 active USB secondary watcher idle backoff cap in ms (2..50, default 16)");

static int gaokun_pm_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[256];
    int n = gaokun_pm_p0_info_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pm_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pm_info_sysctl, "A",
            "Power P0-A active policy bitmask, boot override, and effective wakeup/poll intervals");
#endif // GK3_MAIN
