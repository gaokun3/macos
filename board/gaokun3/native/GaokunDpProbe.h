// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpProbe.h: SC8280XP gaokun3 Milestone-1 DP0 AUX probe.
//
// Scope (deliberately narrow):
//   * gated by boot-arg gk-dp-probe=1, EC C0 DP mode (mux==2 || mux==3),
//     HPD==1, and "USB3 does not own C0";
//   * SBU direction GPIO164, DISPCC DP0 AUX clock, GCC QMP0 clocks/resets,
//     DP0 controller reset, QMP0 DP_AUX-only init, QCOM AUX polling engine,
//     DPCD 0x000..0x00F + EDID base/extension read;
//   * restores every touched resource (default) and returns a structured
//     result + bounded diagnostic text.
//
// Explicit non-goals: link training, DP PLL/mainlink, DPU/INTF0, display
// services, HPD IRQ handling, SYSCTL installation, and any change to shared
// MDSS/DSI clocks, MDSS_GDSC, RPMh MMCX or APPS SMMU.
//
// Kernel integration contract (future GaokunCover / EC battery hook):
//   uint32_t bg = 0;
//   PE_parse_boot_argn("gk-dp-probe", &bg, sizeof(bg));
//   GkDpEcState ec = ...; // from the 0xD3 snapshot: cc, mux, pin, hpd
//   DpProbeRequest request{};
//   request.bootArgValue = bg;
//   request.ec = ec;
//   request.usb3Owned = ...; // true while C0 USB3 host/ssReady owns QMP0
//   DpProbeResult result{};
//   gaokunDpProbeTryOnce(kernelDpMmioBus(), request, result);
//   // publish result through a read-only sysctl / GK3DP log.
// The kernel adapter supplies an MmioBus over kDpProbeWindows[]; this file
// never maps MMIO, sleeps in IOKit, or installs a sysctl.
//
// Boot-arg naming: "gk-dp-probe" (exactly == 1; absent or any other value is
// disabled). The probe is a one-shot: gaokunDpProbeTryOnce() only consumes its
// one-shot slot when all gate conditions pass, so a hot-plug cycle can retry
// after an earlier non-triggering poll.
#pragma once
#include "GaokunDpAux.h"

namespace GaokunDp {

constexpr const char *kDpProbeBootArg = "gk-dp-probe";

// EC 0xD3 decoded state for the connector. Port is implicitly C0/DP0 in M1.
// Fields mirror the gDpMonitor decoding used by the existing dp-observe patch:
//   cc=dcc&3, mux=(dcc>>2)&3, pin=ddi&0xf, hpd=(ddi>>4)&1, irq=(ddi>>5)&1.
struct GkDpEcState {
    bool valid = false;
    uint8_t cc = 0;
    uint8_t mux = 0;
    uint8_t pin = 0;
    uint8_t hpd = 0;
    uint8_t irq = 0;
};

// EC 0xD3 reports DP pin assignment D as 4 or 10 in the two orientations.
// Keep the dedicated DP path unchanged. Other mixed assignments are unknown.
inline bool dpSupportedMux(unsigned mux, unsigned pin) {
    return mux == 2u || (mux == 3u && (pin == 4u || pin == 10u));
}

enum class DpProbeStatus : int32_t {
    Ok = 0,
    // Non-intrusive skips (no MMIO writes performed).
    SkippedBootArg = 1,
    SkippedEcInvalid = 2,
    SkippedUsbMode = 3,       // mux==1: C0 currently USB3-owned
    SkippedNotDpMode = 4,     // mux not 2/3
    SkippedHpdLow = 5,        // hpd != 1
    SkippedUsb3Owned = 6,     // caller says USB3 still owns QMP0
    SkippedAlreadyAttempted = 7,
    // Failures. Rollback is attempted for every failure after the first write.
    FailedPreflight = 20,     // shared clocks/GDSC not in expected state or MMIO read failed
    FailedClock = 21,         // DP0 AUX or QMP0 clock did not start
    FailedDpReset = 22,       // DP0 SW_RESET/PHY_CTRL did not complete
    FailedQmpInit = 23,       // QMP0 reset/COM/AUX init or readback failed
    FailedSbu = 24,           // TLMM GPIO164 readback failed
    FailedAuxInit = 25,       // AUX controller init failed
    FailedDpcd = 26,          // DPCD transport failed after retries
    FailedDpcdInvalid = 27,   // DPCD read but version/lane fields nonsensical
    FailedEdidTransport = 28, // E-DDC read failed after retries
    FailedEdidParse = 29,     // EDID header/checksum invalid
};

inline const char *dpProbeStatusName(DpProbeStatus s) {
    switch (s) {
        case DpProbeStatus::Ok: return "ok";
        case DpProbeStatus::SkippedBootArg: return "skipped_boot_arg";
        case DpProbeStatus::SkippedEcInvalid: return "skipped_ec_invalid";
        case DpProbeStatus::SkippedUsbMode: return "skipped_usb_mode";
        case DpProbeStatus::SkippedNotDpMode: return "skipped_not_dp_mode";
        case DpProbeStatus::SkippedHpdLow: return "skipped_hpd_low";
        case DpProbeStatus::SkippedUsb3Owned: return "skipped_usb3_owned";
        case DpProbeStatus::SkippedAlreadyAttempted: return "skipped_already_attempted";
        case DpProbeStatus::FailedPreflight: return "failed_preflight";
        case DpProbeStatus::FailedClock: return "failed_clock";
        case DpProbeStatus::FailedDpReset: return "failed_dp_reset";
        case DpProbeStatus::FailedQmpInit: return "failed_qmp_init";
        case DpProbeStatus::FailedSbu: return "failed_sbu";
        case DpProbeStatus::FailedAuxInit: return "failed_aux_init";
        case DpProbeStatus::FailedDpcd: return "failed_dpcd";
        case DpProbeStatus::FailedDpcdInvalid: return "failed_dpcd_invalid";
        case DpProbeStatus::FailedEdidTransport: return "failed_edid_transport";
        case DpProbeStatus::FailedEdidParse: return "failed_edid_parse";
    }
    return "unknown";
}

struct DpProbeRequest {
    // Parsed raw value of boot-arg "gk-dp-probe". Exactly 1 enables.
    uint32_t bootArgValue = 0;
    // Snapshot decoded from the EC 0xD3 response for C0 (caller supplies).
    GkDpEcState ec{};
    // True whenever the USB3 host still owns QMP0/C0 (including ssReady).
    bool usb3Owned = false;
    // Default false = rollback everything on success as well as failure,
    // leaving the machine as close to pre-probe state as possible. Later
    // milestones may set true once link training follows immediately.
    bool keepConfigured = false;
    // AUX poll knobs (host tests shorten them). 0 selects the defaults.
    uint32_t pollStepUs = 0;
    uint32_t pollTimeoutUs = 0;
};

// Preserve acquisition flags, never pointers to the temporary probe objects.
struct DpProbeResources {
    bool sbuTouched = false;
    bool auxClockAcquired = false;
    bool gccAuxAcquired = false;
    bool gccComAcquired = false;
    bool gccRefAcquired = false;
    bool gccPipeAcquired = false;
    bool dpTouched = false;
    bool bcrTouched = false;
    bool qmpTouched = false;
    bool auxInited = false;
};

// Filled even for skips/failures where possible. Raw register snapshots are
// included so a read-only sysctl/GK3DP log can show exactly where we stopped.
struct DpProbeResult {
    DpProbeResources held{};
    bool releasePending = false;
    DpProbeStatus status = DpProbeStatus::SkippedBootArg;
    char detail[96] = {};
    GkDpEcState ec{};
    bool bootArgEnabled = false;
    bool usb3Owned = false;
    bool restorePerformed = false; // rollback ran and touched state

    // Shared preconditions (read-only snapshots).
    uint32_t xoCbcr = 0;
    uint32_t mdssGdscr = 0;
    uint32_t mdssInt2Gdscr = 0;
    uint32_t ahbCbcr = 0;
    uint32_t ahbCmd = 0;
    uint32_t ahbCfg = 0;
    uint32_t coreBcr = 0;
    uint32_t usb30Gdscr = 0;

    // DISPCC DP0 AUX clock.
    uint32_t auxCbcrBefore = 0;
    uint32_t auxCbcrAfter = 0;
    uint32_t auxCmdBefore = 0;
    uint32_t auxCmdAfter = 0;
    uint32_t auxCfgBefore = 0;
    uint32_t auxCfgAfter = 0;
    bool auxClockAcquired = false;
    bool auxClockAlreadyOn = false;

    // GCC QMP0 clocks.
    uint32_t gccAuxCbcrBefore = 0, gccAuxCbcrAfter = 0;
    uint32_t gccComAuxCbcrBefore = 0, gccComAuxCbcrAfter = 0;
    uint32_t gccRefCbcrBefore = 0, gccRefCbcrAfter = 0;
    uint32_t gccPipeCbcrBefore = 0, gccPipeCbcrAfter = 0;
    bool gccAuxAcquired = false;
    bool gccComAuxAcquired = false;
    bool gccRefAcquired = false;
    bool gccPipeAcquired = false;

    // QMP reset BCRs + snapshot of writable QMP regs.
    uint32_t bcrPhyBefore = 0, bcrPhyAfter = 0;
    uint32_t bcrComBefore = 0, bcrComAfter = 0;
    bool bcrPulsed = false;
    // qmpSnapshot = pre-probe originals captured BEFORE the BCR reset pulse;
    // qmpAfter = post-init readback (COM DP_ONLY + qmp_v4_dp_aux_init table).
    uint32_t qmpSnapshot[kQmpSnapshotCount] = {};
    uint32_t qmpAfter[kQmpSnapshotCount] = {};
    bool qmpSnapshotValid = false;
    uint32_t qmpModeBefore = 0, qmpModeAfter = 0;
    uint32_t qmpTypecBefore = 0, qmpTypecAfter = 0;
    uint32_t qmpResetOverrideBefore = 0, qmpResetOverrideAfter = 0;

    // SBU direction select GPIO164.
    uint32_t sbuCtlBefore = 0, sbuIoBefore = 0;
    uint32_t sbuCtlAfter = 0, sbuIoAfter = 0;
    uint8_t sbuLevel = 0;
    bool sbuSaved = false;
    bool sbuConfigured = false;

    // DP controller local resets + HW version.
    uint32_t dpHwVersion = 0;
    uint32_t dpSwResetBefore = 0, dpSwResetAfter = 0;
    uint32_t dpPhyCtrlBefore = 0, dpPhyCtrlAfter = 0;
    bool dpResetsDone = false;

    // AUX results.
    DpAuxStatus auxInitStatus = DpAuxStatus::NotInitialized;
    DpAuxStatus dpcdStatus = DpAuxStatus::NotInitialized;
    DpAuxStatus edidStatus = DpAuxStatus::NotInitialized;
    DpAuxStats auxStats{};
    DpDpcdInfo dpcd{};
    DpEdidReadResult edid{};
    bool auxInited = false;
    bool auxDisabled = false;

    // Rollback summary.
    bool rollbackAttempted = false;
    bool rollbackOk = true;
    uint32_t rollbackErrors = 0;
    bool sbuRestored = false;
    bool qmpRestored = false;
    bool dpRestored = false;
    bool bcrRestored = false;
    bool clocksRestored = false;
};

// Pure gate: no MMIO. Callers can use it to decide whether to prepare an
// EC/DP snapshot. Exactly mirrors the fields checked inside Run().
DpProbeStatus gaokunDpProbeGate(uint32_t bootArgValue, const GkDpEcState &ec,
                                bool usb3Owned);

// One full probe attempt (stateless; never runs twice unless called twice).
// Always writes *out (reset at entry). Returns out->status.
DpProbeStatus gaokunDpProbeRun(const MmioBus &bus, const DpProbeRequest &request,
                               DpProbeResult &out);

// Single-owner release after stopping downstream video. Use the original bus
// and result. A second call never writes MMIO, even after a failed readback.
bool gaokunDpProbeRelease(const MmioBus &bus, DpProbeResult &out);

// One-shot wrapper for the future kernel hook: gate first, then claim an
// atomic "attempted" slot. Skips due to gate do NOT consume the slot.
DpProbeStatus gaokunDpProbeTryOnce(const MmioBus &bus, const DpProbeRequest &request,
                                   DpProbeResult &out);

// Bounded, allocation-free diagnostic formatter (one key=value per line).
// Always NUL-terminates when cap > 0; truncates cleanly. The returned length
// excludes the NUL terminator.
uint32_t formatDpProbeResult(const DpProbeResult &result, char *out, size_t cap);

// Same formatter for the compact, most useful one-line status (for GK3DP
// logs where a full multi-line dump is undesirable). Returns chars written
// excluding NUL.
uint32_t formatDpProbeLine(const DpProbeResult &result, char *out, size_t cap);

} // namespace GaokunDp
