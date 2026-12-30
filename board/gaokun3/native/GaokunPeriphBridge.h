// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 Unified Non-Invasive Peripheral Bridge (Bluetooth UART2 + External USB-C xHCI).
// Pure freestanding C++17 (no STL, no exceptions, no RTTI) for batched XNU bring-up.
//
// Hard Safety Invariants:
//   1. Bluetooth UART2 (0x00988000 / GPIO 133): NEVER assert BT_EN reset in
//      ReadOnlySurvey mode (`BT 不复位`).
//   2. External USB-C xHCI: ONLY allow external controllers `c0` (0x0a600000)
//      and `c1` (0x0a800000). HARD-BLOCK paused internal USB MP `0x0a400000`
//      (shared SMMU CB6/CB126) at both policy and MMIO-gate levels.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace GkPeriphBridge {

// --- Verified SC8280XP / Gaokun3 MMIO physical bases ---
constexpr uint64_t kUsbMpPausedBase  = 0x0A400000ULL; // PAUSED: shared CB6/CB126 - FORBIDDEN
constexpr uint64_t kUsbC0XhciBase    = 0x0A600000ULL; // External USB-C port 0
constexpr uint64_t kUsbC1XhciBase    = 0x0A800000ULL; // External USB-C port 1
constexpr uint64_t kBtUart2Base      = 0x00988000ULL; // QUPv3 SE2 Bluetooth UART
constexpr uint32_t kBtEnableGpio     = 133u;          // TLMM GPIO 133 (BT_EN)

// --- GCC clock gates (gaokun3-linux drivers/clk/qcom/gcc-sc8280xp.c) ---
// A gated QUPv3 or DWC3 aperture raises SError on SC8280XP. Survey code must
// read the CC CBCR register first and skip all peripheral MMIO if CLK_OFF=1.
constexpr uint32_t kGccBase          = 0x00100000u;
constexpr uint32_t kGccMapLen        = 0x000AC000u; // covers 0x5d000.. and 0x10084
constexpr uint32_t kCbcrClkOff       = 1u << 31;

// UART2 (QUPv3 wrap0 SE2): s2 0x173a4, m_ahb 0x17004, s_ahb 0x17008,
// core 0x1700c and core_2x 0x17014 (gcc_qupv3_wrap0_*).
// All five share GCC APPS vote register PA 0x00152008 (gcc-sc8280xp.c):
//   s2=BIT(12), m_ahb=BIT(6), s_ahb=BIT(7), core=BIT(8), core_2x=BIT(9).
// Only m_ahb (idx 1) and s_ahb (idx 2) declare hwcg_bit=1.
constexpr uint32_t kGccVotePage      = 0x00152000u;
constexpr uint32_t kGccVoteLen       = 0x00001000u;
constexpr uint32_t kGccAppsVoteOff   = 0x00000008u;
constexpr uint32_t kCbcrHwCtl        = 1u << 1;
constexpr uint32_t kCbcrNocFsmShift  = 28u;
constexpr uint32_t kCbcrNocFsmMask   = 0x7u;
constexpr uint32_t kCbcrNocFsmOn     = 2u;
constexpr unsigned kUart2ClockCount  = 5u;
constexpr uint32_t kUart2ClockCbcr[kUart2ClockCount] = {
    0x173a4u, 0x17004u, 0x17008u, 0x1700cu, 0x17014u,
};
constexpr uint32_t kUart2VoteBits[kUart2ClockCount] = {
    1u << 12, 1u << 6, 1u << 7, 1u << 8, 1u << 9,
};
constexpr uint32_t kUart2HwcgMask    = (1u << 1) | (1u << 2);
// Read-only UART2 RCG observation offsets (never written during survey).
constexpr uint32_t kUart2RcgCmdOff   = 0x173a8u;
constexpr uint32_t kUart2RcgCfgOff   = 0x173acu;

// Matches Linux clk-branch.c (clk_branch2_check_halt + clk_branch_in_hwcg_mode):
// a voted HWCG-capable AHB branch with HW_CTL set dynamically gates CLK_OFF while idle.
static inline bool isUart2BranchHalted(unsigned index, uint32_t cbcr, uint32_t voteWord) {
  if (cbcr == 0xFFFFFFFFu) return true;
  if ((cbcr & kCbcrClkOff) == 0u) return false;
  if (((cbcr >> kCbcrNocFsmShift) & kCbcrNocFsmMask) == kCbcrNocFsmOn) return false;
  if ((kUart2HwcgMask & (1u << index)) != 0u &&
      (cbcr & kCbcrHwCtl) != 0u &&
      (voteWord & kUart2VoteBits[index]) != 0u) {
    return false;
  }
  return true;
}

template <typename Read32Fn>
static inline uint32_t uart2ClockHaltedVoted(Read32Fn read32, uint32_t voteWord,
                                             uint32_t *hwcgOut = nullptr) {
  uint32_t halted = 0u;
  uint32_t hwcg = 0u;
  for (unsigned i = 0u; i < kUart2ClockCount; ++i) {
    const uint32_t v = read32(kGccBase, kUart2ClockCbcr[i]);
    if (v != 0xFFFFFFFFu && (kUart2HwcgMask & (1u << i)) != 0u && (v & kCbcrHwCtl) != 0u) {
      hwcg |= 1u << i;
    }
    if (isUart2BranchHalted(i, v, voteWord)) halted |= 1u << i;
  }
  if (hwcgOut) *hwcgOut = hwcg;
  return halted;
}

// Returns a bit per branch that is gated (or unreadable). Nonzero means the
// UART2 aperture must not be touched.
template <typename Read32Fn>
static inline uint32_t uart2ClockHalted(Read32Fn read32) {
  uint32_t halted = 0u;
  for (unsigned i = 0u; i < kUart2ClockCount; ++i) {
    const uint32_t v = read32(kGccBase, kUart2ClockCbcr[i]);
    if (v == 0xFFFFFFFFu || (v & kCbcrClkOff) != 0u) halted |= 1u << i;
  }
  return halted;
}

// External USB-C clock gate state, same conservative predicate as
// GaokunUsb::clocked(): GDSC on, five USB30 branches and four shared USB
// NoC branches enabled with CLK_OFF clear. 0x3ff means safe to read xHCI.
// c0 (prim) is clocked from 0xf000, c1 (sec) from 0x10000; each includes
// 0x80/0x84 (aggre_usb3_* and cfg_noc_usb3_*). The paused MP base is rejected.
constexpr uint32_t kUsbClockMaskOn = 0x3FFu;
template <typename Read32Fn>
static inline uint32_t usbClockMask(uint32_t xhciBase, Read32Fn read32) {
  if (xhciBase != static_cast<uint32_t>(kUsbC0XhciBase) &&
      xhciBase != static_cast<uint32_t>(kUsbC1XhciBase)) return 0u;
  const uint32_t b = xhciBase == static_cast<uint32_t>(kUsbC1XhciBase)
                         ? 0x10000u : 0x0F000u;
  const uint32_t agg = b + 0x80u;
  const uint32_t branches[5] = {b + 0x10u, b + 0x18u, b + 0x1Cu, agg, agg + 4u};
  uint32_t mask = 0u;
  const uint32_t power = read32(kGccBase, b + 4u);
  if (power != 0xFFFFFFFFu && (power >> 31) != 0u) mask |= 1u;
  for (unsigned i = 0u; i < 5u; ++i) {
    const uint32_t v = read32(kGccBase, branches[i]);
    if (v != 0xFFFFFFFFu && (v & kCbcrClkOff) == 0u && (v & 1u) != 0u)
      mask |= 2u << i;
  }
  const uint32_t common[4] = {0x5D000u, 0x5D01Cu, 0x5D020u, 0x5D024u};
  for (unsigned i = 0u; i < 4u; ++i) {
    const uint32_t v = read32(kGccBase, common[i]);
    if (v != 0xFFFFFFFFu && (v & kCbcrClkOff) == 0u && (v & 1u) != 0u)
      mask |= 64u << i;
  }
  return mask;
}

// xHCI capability/operational register offsets (read-only survey safe).
constexpr uint32_t kXhciCapLenVer    = 0x00u; // [7:0] CAPLENGTH, [31:16] HCIVERSION
constexpr uint32_t kXhciHcsParams1   = 0x04u; // [7:0] MaxSlots, [31:24] MaxPorts
constexpr uint32_t kXhciUsbstsOff    = 0x04u; // Relative to opBase (CAPLENGTH)

// GENI UART2 read-only identification & status offsets.
// gaokun3-linux fc0dc32e1 include/linux/soc/qcom/geni-se.h, relative
// to SE2, not the wrapper. QcaBluetooth qbt_geni_prepare checks bits 15:8.
constexpr uint32_t kGeniFwRevRo      = 0x0068u;
constexpr uint32_t kGeniIfDisableRo  = 0x0064u;
constexpr uint32_t kGeniStatus       = 0x0040u;
constexpr uint32_t kGeniDmaModeEn    = 0x0258u;
constexpr uint32_t kSeHwParam0       = 0x0e24u;
constexpr uint32_t kSeHwParam1       = 0x0e28u;

enum class BringupMode : uint8_t {
  Disabled       = 0, // Do not touch MMIO
  ReadOnlySurvey = 1, // Safe read-only ID/status probe (no resets, no DMA)
  ActiveBringup  = 2, // Full driver init (gated separately per subsystem)
};

struct BridgePolicy {
  BringupMode btMode = BringupMode::Disabled;
  BringupMode usbcMode = BringupMode::Disabled;
  bool allowBtReset = false; // MUST stay false while `BT 不复位` is active
  bool allowUsbC0 = true;
  bool allowUsbC1 = true;
};

static inline bool isAllowedUsbBase(uint64_t physBase, const BridgePolicy &pol) {
  if (physBase == kUsbMpPausedBase) return false; // Hard invariant: never touch USB MP
  if (physBase == kUsbC0XhciBase) return pol.allowUsbC0;
  if (physBase == kUsbC1XhciBase) return pol.allowUsbC1;
  return false;
}

static inline bool isAllowedBtBase(uint64_t physBase) {
  return physBase == kBtUart2Base;
}

struct UsbCSurveyResult {
  uint64_t physBase = 0;
  bool allowed = false;
  bool valid = false;
  uint8_t capLength = 0;
  uint16_t hciVersion = 0;
  uint8_t maxSlots = 0;
  uint8_t maxPorts = 0;
  bool halted = false;
};

struct BtSurveyResult {
  uint64_t physBase = 0;
  bool allowed = false;
  bool valid = false;
  bool resetTouched = false; // Invariant: always false in ReadOnlySurvey
  uint32_t fwRev = 0;
  uint32_t ifDisable = 0;
  uint32_t geniStatus = 0;
};

struct BtVoteSurvey {
  uint32_t haltBefore = 0;
  uint32_t haltAfter = 0;
  uint32_t hwcgMask = 0;
  uint32_t voteOrig = 0;
  uint32_t voteApplied = 0;
  uint32_t addedVotes = 0;
  uint32_t dmaModeEn = 0;
  uint32_t hwParam0 = 0;
  uint32_t hwParam1 = 0;
  // Optional detail is collected with the very same clock vote held.
  uint32_t dmaDebug = 0, gsi = 0, txStatus = 0, rxStatus = 0;
  uint32_t mclk = 0, sclk = 0, m = 0, n = 0, d = 0, dfs = 0;
  bool sampled = false;
  uint32_t rcgCmd = 0;
  uint32_t rcgCfg = 0;
  bool voteConfirmed = false;
  bool restored = false;
};

// Pure read-only xHCI survey using caller-supplied MMIO read32 callback.
// Zero writes, zero resets, zero DMA.
template <typename Read32Fn>
static inline UsbCSurveyResult surveyExternalUsbC(uint64_t physBase,
                                                  const BridgePolicy &pol,
                                                  Read32Fn read32) {
  UsbCSurveyResult r{};
  r.physBase = physBase;
  if (pol.usbcMode == BringupMode::Disabled || !isAllowedUsbBase(physBase, pol)) {
    return r;
  }
  r.allowed = true;
  const uint32_t cap = read32(physBase, kXhciCapLenVer);
  if (cap == 0u || cap == 0xFFFFFFFFu) return r;

  r.capLength = static_cast<uint8_t>(cap & 0xFFu);
  r.hciVersion = static_cast<uint16_t>((cap >> 16) & 0xFFFFu);
  if (r.capLength < 0x20u || r.hciVersion < 0x0096u) return r;

  const uint32_t hcs1 = read32(physBase, kXhciHcsParams1);
  r.maxSlots = static_cast<uint8_t>(hcs1 & 0xFFu);
  r.maxPorts = static_cast<uint8_t>((hcs1 >> 24) & 0xFFu);

  const uint32_t usbsts = read32(physBase, static_cast<uint32_t>(r.capLength) + kXhciUsbstsOff);
  r.halted = (usbsts & 0x1u) != 0;
  r.valid = true;
  return r;
}

// Pure read-only Bluetooth UART2 survey. Never touches GPIO 133 / BT_EN.
template <typename Read32Fn>
static inline BtSurveyResult surveyBtUart2(uint64_t physBase,
                                           const BridgePolicy &pol,
                                           Read32Fn read32) {
  BtSurveyResult r{};
  r.physBase = physBase;
  r.resetTouched = false;
  if (pol.btMode == BringupMode::Disabled || !isAllowedBtBase(physBase)) {
    return r;
  }
  r.allowed = true;
  r.fwRev = read32(physBase, kGeniFwRevRo);
  r.ifDisable = read32(physBase, kGeniIfDisableRo);
  r.geniStatus = read32(physBase, kGeniStatus);
  r.valid = ((r.fwRev >> 8) & 255u) == 2u &&
            r.ifDisable != UINT32_MAX && r.geniStatus != UINT32_MAX;
  return r;
}

// Opt-in reversible clock-voted Bluetooth UART2 survey (`gaokun-bt-survey=2`).
// Temporarily votes only the halted QUP0 SE2 bits in GCC APPS vote (0x00152008),
// reads UART2 strictly read-only, and RMW-clears only the SE2-exclusive bit
// (BIT(12)) if newly added — preserving shared QUP0 AHB/core clocks and any
// concurrent votes (I2C4/SE6/Wi-Fi). Never touches GPIO 133 BT_EN (`BT 不复位`).
template <typename ReadGccFn, typename GccVoteBus, typename ReadUartFn>
static inline BtSurveyResult surveyBtUart2WithClockVote(ReadGccFn readGcc,
                                                        GccVoteBus &voteBus,
                                                        ReadUartFn readUart,
                                                        const BridgePolicy &pol,
                                                        BtVoteSurvey &vs,
                                                        unsigned pollLimit = 200u, bool detail = false,
                                                        bool (*run)(const BtSurveyResult &, const BtVoteSurvey &, void *) = nullptr,
                                                        void *context = nullptr) {
  BtSurveyResult r{};
  r.physBase = kBtUart2Base;
  r.resetTouched = false;
  vs = {};
  if (pol.btMode == BringupMode::Disabled || !isAllowedBtBase(kBtUart2Base)) {
    return r;
  }

  const auto inspect = [&]() {
    if (!detail || !r.valid) return;
    vs.dmaDebug = readUart(kBtUart2Base, 0xe40u);
    vs.gsi = readUart(kBtUart2Base, 0xe18u);
    // Only status, never dequeue data from the receive FIFO.
    vs.txStatus = readUart(kBtUart2Base, 0x800u);
    vs.rxStatus = readUart(kBtUart2Base, 0x804u);
    vs.mclk = readUart(kBtUart2Base, 0x048u);
    vs.sclk = readUart(kBtUart2Base, 0x04cu);
    vs.m = readGcc(kGccBase, kUart2RcgCmdOff + 8u);
    vs.n = readGcc(kGccBase, kUart2RcgCmdOff + 12u);
    vs.d = readGcc(kGccBase, kUart2RcgCmdOff + 16u);
    vs.dfs = readGcc(kGccBase, kUart2RcgCmdOff + 20u);
    vs.sampled = true;
  };

  vs.haltBefore = uart2ClockHaltedVoted(readGcc, 0u, &vs.hwcgMask);
  vs.haltAfter = vs.haltBefore;

  if (vs.haltBefore == 0u) {
    vs.voteConfirmed = true;
    vs.restored = true;
    vs.rcgCmd = readGcc(kGccBase, kUart2RcgCmdOff);
    vs.rcgCfg = readGcc(kGccBase, kUart2RcgCfgOff);
    r = surveyBtUart2(kBtUart2Base, pol, readUart);
    vs.dmaModeEn = readUart(kBtUart2Base, kGeniDmaModeEn);
    vs.hwParam0 = readUart(kBtUart2Base, kSeHwParam0);
    vs.hwParam1 = readUart(kBtUart2Base, kSeHwParam1);
    inspect();
    if (vs.sampled && run && !run(r, vs, context)) vs.restored = false;
    return r;
  }

  vs.voteOrig = voteBus.read(kGccAppsVoteOff);
  if (vs.voteOrig == 0xFFFFFFFFu) return r;

  uint32_t addBits = 0u;
  for (unsigned i = 0u; i < kUart2ClockCount; ++i) {
    if (vs.haltBefore & (1u << i)) addBits |= kUart2VoteBits[i];
  }
  vs.voteApplied = vs.voteOrig | addBits;
  vs.addedVotes = vs.voteApplied & ~vs.voteOrig;
  if (vs.addedVotes != 0u) {
    voteBus.write(kGccAppsVoteOff, vs.voteApplied);
  }

  const uint32_t ack = voteBus.read(kGccAppsVoteOff);
  vs.voteConfirmed = (ack != 0xFFFFFFFFu) && ((ack & addBits) == addBits);
  if (vs.voteConfirmed) {
    for (unsigned iter = 0u; iter < pollLimit; ++iter) {
      vs.haltAfter = uart2ClockHaltedVoted(readGcc, ack, &vs.hwcgMask);
      if (vs.haltAfter == 0u) break;
      voteBus.delayUs(1u);
    }
    if (vs.haltAfter == 0u) {
      vs.rcgCmd = readGcc(kGccBase, kUart2RcgCmdOff);
      vs.rcgCfg = readGcc(kGccBase, kUart2RcgCfgOff);
      r = surveyBtUart2(kBtUart2Base, pol, readUart);
      vs.dmaModeEn = readUart(kBtUart2Base, kGeniDmaModeEn);
      vs.hwParam0 = readUart(kBtUart2Base, kSeHwParam0);
      vs.hwParam1 = readUart(kBtUart2Base, kSeHwParam1);
      inspect();
      // An active engine must retain its clock until restart.
      if (vs.sampled && run && !run(r, vs, context)) return r;
    }
  }

  // RMW-clear ONLY the SE2-exclusive vote bit (BIT(12)) if we added it.
  // Never clear shared QUP0 AHB/core bits or concurrent subsystem votes.
  const uint32_t clearBits = vs.addedVotes & kUart2VoteBits[0];
  if (clearBits != 0u) {
    const uint32_t cur = voteBus.read(kGccAppsVoteOff);
    if (cur != 0xFFFFFFFFu) {
      voteBus.write(kGccAppsVoteOff, cur & ~clearBits);
      const uint32_t after = voteBus.read(kGccAppsVoteOff);
      vs.restored = (after != 0xFFFFFFFFu) && ((after & clearBits) == 0u);
    }
  } else {
    vs.restored = true;
  }
  return r;
}

// --- Freestanding compact single-line telemetry formatter (no snprintf/STL) ---
namespace detail {

static inline void appendStr(char *dst, size_t cap, size_t &pos, const char *s) {
  if (!dst || !s || cap == 0) return;
  while (*s && pos + 1u < cap) dst[pos++] = *s++;
  dst[pos] = '\0';
}

static inline void appendU32(char *dst, size_t cap, size_t &pos, uint32_t v) {
  char tmp[12];
  size_t n = 0;
  if (v == 0) {
    tmp[n++] = '0';
  } else {
    while (v > 0) {
      tmp[n++] = static_cast<char>('0' + (v % 10u));
      v /= 10u;
    }
  }
  while (n > 0 && pos + 1u < cap) dst[pos++] = tmp[--n];
  if (cap > 0) dst[pos] = '\0';
}

static inline void appendHex32(char *dst, size_t cap, size_t &pos, uint32_t v, size_t digits) {
  static constexpr char kHex[] = "0123456789abcdef";
  for (size_t i = digits; i > 0 && pos + 1u < cap; --i) {
    dst[pos++] = kHex[(v >> ((i - 1u) * 4u)) & 0xFu];
  }
  if (cap > 0) dst[pos] = '\0';
}

} // namespace detail

// Format compact boot-log row:
//   "USBC c0=1 ver=0110 slots=32 ports=2 hlt=1"
static inline size_t formatUsbCRow(char *out, size_t cap, const char *tag,
                                   const UsbCSurveyResult &r) {
  if (!out || cap == 0) return 0;
  size_t pos = 0;
  out[0] = '\0';
  detail::appendStr(out, cap, pos, "USBC ");
  detail::appendStr(out, cap, pos, tag ? tag : "cx");
  detail::appendStr(out, cap, pos, "=");
  detail::appendU32(out, cap, pos, r.valid ? 1u : 0u);
  detail::appendStr(out, cap, pos, " ver=");
  detail::appendHex32(out, cap, pos, r.hciVersion, 4);
  detail::appendStr(out, cap, pos, " slots=");
  detail::appendU32(out, cap, pos, r.maxSlots);
  detail::appendStr(out, cap, pos, " ports=");
  detail::appendU32(out, cap, pos, r.maxPorts);
  detail::appendStr(out, cap, pos, " hlt=");
  detail::appendU32(out, cap, pos, r.halted ? 1u : 0u);
  return pos;
}

// Format compact boot-log row:
//   "BT0 ok=1 rst=0 rev=00000201 dis=0 st=00000000"
static inline size_t formatBtRow(char *out, size_t cap, const BtSurveyResult &r) {
  if (!out || cap == 0) return 0;
  size_t pos = 0;
  out[0] = '\0';
  detail::appendStr(out, cap, pos, "BT0 ok=");
  detail::appendU32(out, cap, pos, r.valid ? 1u : 0u);
  detail::appendStr(out, cap, pos, " rst=");
  detail::appendU32(out, cap, pos, r.resetTouched ? 1u : 0u);
  detail::appendStr(out, cap, pos, " rev=");
  detail::appendHex32(out, cap, pos, r.fwRev, 8);
  detail::appendStr(out, cap, pos, " dis=");
  detail::appendU32(out, cap, pos, r.ifDisable & 1u);
  detail::appendStr(out, cap, pos, " st=");
  detail::appendHex32(out, cap, pos, r.geniStatus, 8);
  return pos;
}

// Format compact clock-voted Bluetooth survey row:
//   "BT0 ok=1 rst=0 rev=00000201 h=1->0 v=0/1000/1 d=0 p0=00201000"
static inline size_t formatBtVoteRow(char *out, size_t cap,
                                     const BtSurveyResult &r,
                                     const BtVoteSurvey &v) {
  if (!out || cap == 0) return 0;
  size_t pos = 0;
  out[0] = '\0';
  detail::appendStr(out, cap, pos, "BT0 ok=");
  detail::appendU32(out, cap, pos, r.valid ? 1u : 0u);
  detail::appendStr(out, cap, pos, " rst=");
  detail::appendU32(out, cap, pos, r.resetTouched ? 1u : 0u);
  detail::appendStr(out, cap, pos, " rev=");
  detail::appendHex32(out, cap, pos, r.fwRev, 8);
  detail::appendStr(out, cap, pos, " h=");
  detail::appendHex32(out, cap, pos, v.haltBefore, 2);
  detail::appendStr(out, cap, pos, "->");
  detail::appendHex32(out, cap, pos, v.haltAfter, 2);
  detail::appendStr(out, cap, pos, " v=");
  detail::appendHex32(out, cap, pos, v.voteOrig, 4);
  detail::appendStr(out, cap, pos, "/");
  detail::appendHex32(out, cap, pos, v.voteApplied, 4);
  detail::appendStr(out, cap, pos, "/");
  detail::appendU32(out, cap, pos, v.restored ? 1u : 0u);
  detail::appendStr(out, cap, pos, " d=");
  detail::appendU32(out, cap, pos, v.dmaModeEn & 1u);
  detail::appendStr(out, cap, pos, " p0=");
  detail::appendHex32(out, cap, pos, v.hwParam0, 8);
  return pos;
}

} // namespace GkPeriphBridge
