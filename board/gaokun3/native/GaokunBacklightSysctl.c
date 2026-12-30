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
// XNU retries EAGAIN inside sysctl. A disabled or busy snapshot must return
// to the reader even when the counters cannot advance.
static int gaokun_snapshot_out(struct sysctl_req *req, char *text, size_t capacity, int n) {
    if (n <= 0) return EBUSY;
    if ((size_t)n > capacity) return EOVERFLOW;
    return SYSCTL_OUT(req, text, (size_t)n);
}

#if GK3_MAIN
// Only the button worker performs MMIO. A read never starts the probe.
extern int gaokun_nap_native(void);
extern int gaokun_pon_request(int);
static int gaokun_pon_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value = gaokun_pon_request(0), changed = 0;
    int rc = sysctl_io_number(req, value, sizeof value, &value, &changed);
    if (rc || !changed) return rc;
    if (gaokun_nap_native()) return EBUSY;
    if (value < 1 || value > 5) return EINVAL;
    return gaokun_pon_request(value) ? EBUSY : 0;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pon, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pon_sysctl, "I", "PON bit 7 check (1), awake observation (2), masked parent (3), one-shot IRQ (4), or direct IRQ (5)");

extern int gaokun_wake_read(char *, size_t);
static int gaokun_wake_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[512];
    int n = gaokun_wake_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_wake, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_wake_sysctl, "A", "PMIC power and parent interrupt snapshots");

extern int gaokun_scan_read(char *, size_t);
static int gaokun_scan_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[160];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_scan_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_scan, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_scan_sysctl, "A", "Awake dual DPU frame counters and virtual timer bounds");

extern int gaokun_rpmh_read(char *, size_t);
static int gaokun_rpmh_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[224];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_rpmh_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
// Explicit reads only. Skip the hardware probe during sysctl enumeration.
SYSCTL_PROC(_kern, OID_AUTO, gaokun_rpmh, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_rpmh_sysctl, "A", "Awake SC8280XP RPMh sleep counts and ticks");

// Explicit one-shot request after the PMIC comparator check. The last
// possible point of submission independently verifies the armed alarm.
extern uint32_t gaokun_core_trial;
extern int gaokun_alarm_action(int);
static int gaokun_core_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=(int)__atomic_load_n(&gaokun_core_trial,__ATOMIC_ACQUIRE), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1) return EINVAL;
    const unsigned alarm=(unsigned)gaokun_alarm_action(0);
    if ((alarm&0xffffffu)!=3 || ((alarm>>24)&19u)!=19u) return EBUSY;
    unsigned expected=0;
    return __atomic_compare_exchange_n(&gaokun_core_trial,&expected,1u,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_core, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_core_sysctl, "I", "One RTC-guarded CPU0 power collapse trial");

extern uint32_t gaokun_domain_check;
static int gaokun_domain_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=(int)__atomic_load_n(&gaokun_domain_check,__ATOMIC_ACQUIRE), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1 && value!=2 && value!=3) return EINVAL;
    const unsigned alarm=(unsigned)gaokun_alarm_action(0);
    if ((alarm&0xffffffu)!=3 || ((alarm>>24)&19u)!=19u) return EBUSY;
    if (__atomic_load_n(&gaokun_core_trial,__ATOMIC_ACQUIRE)!=1) return EBUSY;
    unsigned expected=0;
    return __atomic_compare_exchange_n(&gaokun_domain_check,&expected,(unsigned)value,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_domain, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_domain_sysctl, "I", "OSI until reboot (1), add PDC (2), request cluster sleep (3)");

extern uint32_t gaokun_vector_check;
static int gaokun_vector_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    uint32_t mask=__atomic_load_n(&gaokun_vector_check,__ATOMIC_ACQUIRE);
    return SYSCTL_OUT(req,&mask,sizeof(mask));
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_vector, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_vector_sysctl, "I", "Primary reset data checks before and after cache maintenance");

extern int gaokun_bcm_check(void);
static int gaokun_bcm_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int status=gaokun_bcm_check();
    return SYSCTL_OUT(req,&status,sizeof(status));
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_bcm, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_bcm_sysctl, "I", "Boot BCM mirror check (6 matched, no hardware writes)");

extern int gaokun_tcs_request(int);
static int gaokun_tcs_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_tcs_request(0), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1) return EINVAL;
    return gaokun_tcs_request(value)==0 ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_tcs, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_tcs_sysctl, "I", "DRV2 occupancy before PSCI and at primary resume");

extern int gaokun_links_request(int);
static int gaokun_links_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_links_request(0), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1) return EINVAL;
    return gaokun_links_request(value)==0 ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_links, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_links_sysctl, "I", "NVMe and WLAN LTSSM at arm and before PSCI");

extern int gaokun_pcpm_request(int);
static int gaokun_pcpm_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_pcpm_request(0), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1) return EINVAL;
    return gaokun_pcpm_request(value)==0 ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pcpm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_pcpm_sysctl, "I", "PCI power and pending transactions at arm and before PSCI");

extern int gaokun_wmsi_request(int);
static int gaokun_wmsi_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_wmsi_request(0), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1) return EINVAL;
    return gaokun_wmsi_request(value)==0 ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_wmsi, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_wmsi_sysctl, "I", "WLAN root MSI pending at arm, before PSCI and early resume");

extern int gaokun_wifi_hold_request(int);
static int gaokun_wifi_hold_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_wifi_hold_request(0), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1) return EINVAL;
    return gaokun_wifi_hold_request(value)==0 ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_wifi_hold_sysctl, "I", "One desktop ath11k worker pause and release");

extern int gaokun_wifi_drain_request(int);
static int gaokun_wifi_drain_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_wifi_drain_request(0), changed=0;
    const int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value<1 || value>6) return EINVAL;
    return gaokun_wifi_drain_request(value)==0 ? 0 : EBUSY;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_wifi_drain, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_wifi_drain_sysctl, "I", "Desktop WLAN admission and queue observation");

extern int gaokun_pcie_read(char *, size_t);
static int gaokun_pcie_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[224];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_pcie_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
// Explicit reads only. Skip the hardware probe during sysctl enumeration.
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pcie, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_pcie_sysctl, "A", "Awake PCIe root policy and L1/L1.1/L1.2/L2 counters");

extern int gaokun_queues_read(char *, size_t);
static int gaokun_queues_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[224];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_queues_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_queues, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_queues_sysctl, "A", "NVMe doorbell pairs and boot journal status");

extern int gaokun_smart_pm_read(char *, size_t);
static int gaokun_smart_pm_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[128];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_smart_pm_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_smart_pm, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_smart_pm_sysctl, "A", "SMART admin command ownership for suspend admission");

extern int gaokun_rsc_sleep_read(char *, size_t);
static int gaokun_rsc_sleep_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[224];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_rsc_sleep_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
// Explicit reads only. Skip the hardware probe during sysctl enumeration.
SYSCTL_PROC(_kern, OID_AUTO, gaokun_rsc_sleep, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_rsc_sleep_sysctl, "A", "Awake SC8280XP DRV2 command masks and cached PSCI features");

extern int gaokun_alarm_read(char *, size_t);
static int gaokun_alarm_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[320];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_alarm_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
// Explicit reads only. Skip the hardware probe during sysctl enumeration.
SYSCTL_PROC(_kern, OID_AUTO, gaokun_alarm, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_alarm_sysctl, "A", "Awake PMK8280 RTC alarm route and state");

extern int gaokun_alarm_request(int);
static int gaokun_alarm_trial_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_alarm_request(0), changed=0;
    int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1 && value!=2 && value!=3 && value!=4) return EINVAL;
    return gaokun_alarm_request(value)<0 ? EBUSY : 0;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_alarm_trial, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_alarm_trial_sysctl, "I", "PMK8280 comparator test (1 empty, 3 preserve expired) then single sleep wake (2, or 4 for 90s key backstop)");

extern int gaokun_pulse_request(int);
static int gaokun_pulse_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value=gaokun_pulse_request(0), changed=0;
    int error=sysctl_io_number(req,value,sizeof value,&value,&changed);
    if (error || !changed) return error;
    if (value!=1 && value!=90 && value!=91) return EINVAL;
    return gaokun_pulse_request(value)<0 ? EBUSY : 0;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pulse, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_pulse_sysctl, "I", "Dark display only: 1 preflight, 90 pulse, 91 wait for a 20s or 120s software nap, 26 resumed");

extern int gaokun_dark_read(char *, size_t);
static int gaokun_dark_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[224];
    if (!req->oldptr) return SYSCTL_OUT(req, NULL, sizeof(text));
    const int n = gaokun_dark_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
// Explicit reads only. Skip the hardware probe during sysctl enumeration.
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dark, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_MASKED,
            NULL, 0, gaokun_dark_sysctl, "A", "Awake display gate and DPU scanout on an already blank panel");

extern int gaokun_sleep_read(char *, size_t);
static int gaokun_sleep_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[640];
    int n = gaokun_sleep_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_sleep, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_sleep_sysctl, "A", "Gaokun3 passive CPU and block request snapshot");

extern int gaokun_drain_read(char *, size_t);
extern void gaokun_drain_check(void);
extern void gaokun_pause_check(void);
extern int gaokun_nap_arm(void);
extern int gaokun_nap_recycle(void);
extern int gaokun_nap_read(char *,size_t);
static int gaokun_nap_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[256];
    const int n=gaokun_nap_read(text,sizeof(text));
    return gaokun_snapshot_out(req,text,sizeof(text),n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_nap, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_nap_sysctl, "A", "Bounded platform sleep trial");
extern int gaokun_flush_check(void);
extern int gaokun_flush_read(char *, size_t);
static int gaokun_flush_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr || kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char text[256];
    const int n = gaokun_flush_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_flush, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_flush_sysctl, "A", "Internal NVMe flush and quiet-window counters");
extern int gaokun_pause_read(char *, size_t);
static int gaokun_pause_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[320];
    int n = gaokun_pause_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pause, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_pause_sysctl, "A", "Bounded storage dispatch pause counters");

static int gaokun_drain_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[320];
    int n = gaokun_drain_read(text, sizeof(text));
    return gaokun_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_drain, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_drain_sysctl, "A", "Block and journal quiet-window counters");

static int gaokun_drain_check_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = 0, changed = 0;
    const int error = sysctl_io_number(req, value, sizeof value, &value, &changed);
    if (error || !changed) return error;
    if (kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    if (gaokun_nap_native()) return EBUSY;
    if (value == 1) gaokun_drain_check();
    else if (value == 2) gaokun_pause_check();
    else if (value == 3) return gaokun_flush_check() ? EBUSY : 0;
    else if (value == 4) return gaokun_nap_arm() ? EBUSY : 0;
    else if (value == 5) return gaokun_nap_recycle() ? EBUSY : 0;
    else return EINVAL;
    return 0;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_drain_check, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_drain_check_sysctl, "I",
            "Root: 1 observes quiet, 2 pauses dispatch, 3 requests a 2 ms hold after the next internal flush within 3 s, 4 arms one software sleep, 5 retires a verified wake with gkr=3.");
#endif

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
    char text[512]; // The guard and handoff fields bring the maximum to 399 bytes.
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
