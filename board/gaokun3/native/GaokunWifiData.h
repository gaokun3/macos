// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 WCN6855 (QCA6390/ath11k) W6 Data Path & Association Engine.
// Pure freestanding C++17 (no STL, no exceptions, no RTTI) suitable for XNU
// kernel integration and host ASan/UBSan verification.
//
// Upstream references (gaokun3-linux/drivers/net/wireless/ath/ath11k/):
//   - wmi.h: WMI_GRP_VDEV (0x5), WMI_GRP_PEER (0x6), WMI_TAG_* (80..101),
//            WMI_VDEV_TYPE_STA (2), WMI_CIPHER_AES_CCM (0x4)
//   - hal_desc.h: struct hal_tcl_data_cmd, HAL_TCL_DATA_CMD_INFO0..4,
//                 enum hal_tcl_encap_type, enum hal_encrypt_type
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace GkWifiData {

// --- Upstream ath11k WMI VDEV & PEER command IDs ---
constexpr uint32_t kWmiCmdVdevCreate       = 0x5001u; // WMI_VDEV_CREATE_CMDID
constexpr uint32_t kWmiCmdVdevDelete       = 0x5002u; // WMI_VDEV_DELETE_CMDID
constexpr uint32_t kWmiCmdVdevStartRequest = 0x5003u; // WMI_VDEV_START_REQUEST_CMDID
constexpr uint32_t kWmiCmdVdevUp           = 0x5005u; // WMI_VDEV_UP_CMDID
constexpr uint32_t kWmiCmdVdevStop         = 0x5006u; // WMI_VDEV_STOP_CMDID
constexpr uint32_t kWmiCmdVdevDown         = 0x5007u; // WMI_VDEV_DOWN_CMDID
constexpr uint32_t kWmiCmdVdevSetParam     = 0x5008u; // WMI_VDEV_SET_PARAM_CMDID
constexpr uint32_t kWmiCmdVdevInstallKey   = 0x5009u; // WMI_VDEV_INSTALL_KEY_CMDID

constexpr uint32_t kWmiCmdPeerCreate       = 0x6001u; // WMI_PEER_CREATE_CMDID
constexpr uint32_t kWmiCmdPeerDelete       = 0x6002u; // WMI_PEER_DELETE_CMDID
constexpr uint32_t kWmiCmdPeerSetParam     = 0x6004u; // WMI_PEER_SET_PARAM_CMDID
constexpr uint32_t kWmiCmdPeerAssoc        = 0x6005u; // WMI_PEER_ASSOC_CMDID

// --- Upstream ath11k WMI TLV tags (wmi.h enum wmi_tlv_tag) ---
constexpr uint16_t kWmiTagArrayByte          = 0x0011u; // 17
constexpr uint16_t kWmiTagVdevStartRespEvt   = 0x0028u; // 40
constexpr uint16_t kWmiTagChannel            = 0x0050u; // 80
constexpr uint16_t kWmiTagVdevCreateCmd      = 0x0056u; // 86
constexpr uint16_t kWmiTagVdevDeleteCmd      = 0x0057u; // 87
constexpr uint16_t kWmiTagVdevStartReqCmd    = 0x0058u; // 88
constexpr uint16_t kWmiTagVdevUpCmd          = 0x005Cu; // 92
constexpr uint16_t kWmiTagVdevStopCmd        = 0x005Du; // 93
constexpr uint16_t kWmiTagVdevDownCmd        = 0x005Eu; // 94
constexpr uint16_t kWmiTagVdevSetParamCmd    = 0x005Fu; // 95
constexpr uint16_t kWmiTagVdevInstallKeyCmd  = 0x0060u; // 96
constexpr uint16_t kWmiTagPeerCreateCmd      = 0x0061u; // 97
constexpr uint16_t kWmiTagPeerDeleteCmd      = 0x0062u; // 98
constexpr uint16_t kWmiTagPeerSetParamCmd    = 0x0064u; // 100
constexpr uint16_t kWmiTagPeerAssocCmd       = 0x0065u; // 101

constexpr uint32_t kWmiVdevTypeSta           = 2u;
constexpr uint32_t kWmiCipherNone            = 0x0u;
constexpr uint32_t kWmiCipherAesCcm          = 0x4u; // WMI_CIPHER_AES_CCM
constexpr uint32_t kWmiKeyFlagPairwise       = 0x00u;
constexpr uint32_t kWmiKeyFlagGroup          = 0x01u;

// --- Ethernet / 802.11 / EAPOL constants ---
constexpr uint16_t kEtherTypeIpv4            = 0x0800u;
constexpr uint16_t kEtherTypeArp             = 0x0806u;
constexpr uint16_t kEtherTypeIpv6            = 0x86DDu;
constexpr uint16_t kEtherTypeEapol           = 0x888Eu;
constexpr size_t   kEthHeaderBytes           = 14u;
constexpr size_t   kDot11DataHdrBytes        = 24u;
constexpr size_t   kLlcSnapBytes             = 8u;
constexpr size_t   kMaxFrameBytes            = 2048u;

// --- Upstream HAL TCL descriptor enums (hal_desc.h) ---
enum class HalTclEncap : uint8_t {
  Raw        = 0,
  NativeWifi = 1,
  Ethernet   = 2,
  Dot3       = 3,
};

enum class HalEncryptType : uint8_t {
  Wep40    = 0,
  Wep104   = 1,
  TkipNoMic = 2,
  Wep128   = 3,
  TkipMic  = 4,
  Wapi     = 5,
  Ccmp128  = 6,
  Open     = 7,
  Ccmp256  = 8,
  Gcmp128  = 9,
};

// Packed 28-byte hardware descriptor matching Linux `struct hal_tcl_data_cmd`.
struct __attribute__((packed)) HalTclDataCmd {
  uint32_t bufAddrLow;
  uint32_t bufAddrHighAndCookie;
  uint32_t info0;
  uint32_t info1;
  uint32_t info2;
  uint32_t info3;
  uint32_t info4;
};
static_assert(sizeof(HalTclDataCmd) == 28, "HalTclDataCmd must be 28 bytes");

struct HalWbmCompletion {
  uint32_t bufAddrLow;
  uint32_t bufAddrHighAndCookie;
  uint32_t info0;
  uint32_t info1;
  uint32_t tail[4];
};
static_assert(sizeof(HalWbmCompletion)==32);

// --- Little-endian helpers ---
static inline void putLe16(uint8_t *dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>(v & 0xFFu);
  dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

static inline void putLe32(uint8_t *dst, uint32_t v) {
  dst[0] = static_cast<uint8_t>(v & 0xFFu);
  dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

static inline uint16_t getBe16(const uint8_t *src) {
  return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) | src[1]);
}

static inline void putBe16(uint8_t *dst, uint16_t v) {
  dst[0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  dst[1] = static_cast<uint8_t>(v & 0xFFu);
}

static inline uint32_t getLe32(const uint8_t *src) {
  return static_cast<uint32_t>(src[0]) |
         (static_cast<uint32_t>(src[1]) << 8) |
         (static_cast<uint32_t>(src[2]) << 16) |
         (static_cast<uint32_t>(src[3]) << 24);
}

static inline uint32_t wmiTlvHeader(uint16_t tag, uint16_t len) {
  return (static_cast<uint32_t>(tag) << 16) | static_cast<uint32_t>(len);
}

static inline size_t align4(size_t n) { return (n + 3u) & ~static_cast<size_t>(3u); }

// Pack 6-byte MAC into WMI `struct wmi_mac_addr` (2 x u32 little-endian).
static inline void packWmiMacAddr(uint8_t *dst, const uint8_t mac[6]) {
  dst[0] = mac[0];
  dst[1] = mac[1];
  dst[2] = mac[2];
  dst[3] = mac[3];
  dst[4] = mac[4];
  dst[5] = mac[5];
  dst[6] = 0;
  dst[7] = 0;
}

// --- WMI VDEV / Peer / Key Command Builders ---
// Every command begins with a 4-byte `wmi_cmd_hdr` (`cmd_id`) followed by
// 4-byte-aligned TLVs. Returns total written bytes, or 0 on buffer overflow.

static inline size_t buildVdevCreateCmd(uint8_t *out, size_t cap,
                                        uint32_t vdevId, uint32_t pdevId,
                                        const uint8_t localMac[6], uint32_t streams=1) {
  // WCN6855 single_pdev_only. ath11k/wmi.c:ath11k_wmi_vdev_create().
  constexpr size_t kTotal = 4 + 40 + 4 + 2 * 16;
  if (!out || !localMac || cap < kTotal || pdevId != 0 || !streams || streams > 2) return 0;
  putLe32(out, kWmiCmdVdevCreate);
  putLe32(out + 4, wmiTlvHeader(kWmiTagVdevCreateCmd, 36));
  putLe32(out + 8, vdevId);
  putLe32(out + 12, kWmiVdevTypeSta);
  putLe32(out + 16, 0);
  packWmiMacAddr(out + 20, localMac);
  putLe32(out + 28, 2);
  putLe32(out + 32, pdevId);
  putLe32(out + 36, 0);
  putLe32(out + 40, 0);
  putLe32(out + 44, wmiTlvHeader(18, 32));
  for (unsigned band=0; band<2; ++band) {
    auto *t = out + 48 + 16*band;
    putLe32(t, wmiTlvHeader(411, 12)); // WMI_TAG_VDEV_TXRX_STREAMS
    putLe32(t + 4, band);
    putLe32(t + 8, streams);
    putLe32(t + 12, streams);
  }
  return kTotal;
}

// ath11k fc0dc32e1 wmi.h, wmi.c. Offsets below include the TLV header,
// but not the 4-byte WMI command word. Only 20 MHz STA operation here.
static inline size_t buildVdevStartCmd(uint8_t *out, size_t cap, uint32_t id,
                                       uint32_t mhz, uint32_t center, uint32_t mode,
                                       const uint8_t *ssid, size_t len,
                                       uint16_t beacon=100, uint8_t dtim=1) {
  if (!out || cap<144 || !ssid || !len || len>32 || !beacon || !dtim || center!=mhz) return 0;
  for (unsigned i=0;i<144;i++) out[i]=0;
  putLe32(out,kWmiCmdVdevStartRequest);
  auto *t=out+4;
  putLe32(t,wmiTlvHeader(kWmiTagVdevStartReqCmd,104));
  putLe32(t+4,id);
  putLe32(t+12,beacon);
  putLe32(t+16,dtim);
  putLe32(t+20,8); // LDPC_RX_ENABLED, no SW encryption or PMF override
  putLe32(t+24,uint32_t(len));
  for (size_t i=0;i<len;i++) t[28+i]=ssid[i];
  putLe32(t+76,1);
  putLe32(t+80,1);
  auto *c=t+108;
  putLe32(c,wmiTlvHeader(kWmiTagChannel,24));
  putLe32(c+4,mhz);
  putLe32(c+8,center);
  putLe32(c+16,mode);
  putLe32(c+20,0x00141400);
  putLe32(c+24,0x00001400);
  putLe32(c+28,wmiTlvHeader(18,0)); // no NOA descriptors
  return 144;
}

static inline size_t buildVdevUpCmd(uint8_t *out, size_t cap, uint32_t id,
                                    uint32_t aid, const uint8_t bssid[6]) {
  if (!out || !bssid || cap<40 || !aid || aid>2007) return 0;
  for(unsigned i=0;i<40;i++) out[i]=0;
  putLe32(out,kWmiCmdVdevUp);
  putLe32(out+4,wmiTlvHeader(kWmiTagVdevUpCmd,32));
  putLe32(out+8,id);
  putLe32(out+12,aid);
  packWmiMacAddr(out+16,bssid);
  return 40;
}

static inline size_t buildVdevDownCmd(uint8_t *out, size_t cap, uint32_t vdevId) {
  constexpr size_t kBody = 4u;
  constexpr size_t kTotal = 4u + 4u + kBody;
  if (!out || cap < kTotal) return 0;
  putLe32(out + 0, kWmiCmdVdevDown);
  putLe32(out + 4, wmiTlvHeader(kWmiTagVdevDownCmd, kBody));
  putLe32(out + 8, vdevId);
  return kTotal;
}

static inline size_t buildPeerCreateCmd(uint8_t *out, size_t cap,
                                        uint32_t vdevId, const uint8_t peerMac[6],
                                        uint32_t peerType = 0u) {
  constexpr size_t kBody = 16u;
  constexpr size_t kTotal = 4u + 4u + kBody;
  if (!out || !peerMac || cap < kTotal) return 0;
  putLe32(out + 0, kWmiCmdPeerCreate);
  putLe32(out + 4, wmiTlvHeader(kWmiTagPeerCreateCmd, kBody));
  putLe32(out + 8, vdevId);
  packWmiMacAddr(out + 12, peerMac);
  putLe32(out + 20, peerType);
  return kTotal;
}

// 11a OFDM in half-Mbit/s units. No unnegotiated HT/VHT/HE rates.
constexpr uint8_t kOfdmRates[]={12,18,24,36,48,72,96,108};
static inline size_t buildPeerAssocCmd(uint8_t *out, size_t cap,
                                       uint32_t id, const uint8_t peer[6],
                                       uint32_t aid, uint32_t flags,
                                       uint32_t mode, uint32_t nss,
                                       uint16_t caps=0, const uint8_t *rates=kOfdmRates,
                                       unsigned count=sizeof(kOfdmRates)) {
  const size_t padded=align4(count), total=204+padded;
  if (!out || !peer || !aid || aid>2007 || !rates || !count || count>8 || cap<total) return 0;
  for(size_t i=0;i<total;i++) out[i]=0;
  putLe32(out,kWmiCmdPeerAssoc);
  auto *t=out+4;
  putLe32(t,wmiTlvHeader(kWmiTagPeerAssocCmd,160));
  packWmiMacAddr(t+4,peer);
  putLe32(t+12,id);
  putLe32(t+16,1);
  putLe32(t+20,aid);
  putLe32(t+24,flags);
  putLe32(t+28,caps);
  putLe32(t+32,1);
  putLe32(t+52,nss);
  putLe32(t+60,mode);
  putLe32(t+72,count);
  t+=164;
  putLe32(t,wmiTlvHeader(kWmiTagArrayByte,uint16_t(padded)));
  for(unsigned i=0;i<count;i++) t[4+i]=rates[i];
  t+=4+padded;
  putLe32(t,wmiTlvHeader(kWmiTagArrayByte,0));
  putLe32(t+4,wmiTlvHeader(102,20)); // wmi_vht_rate_set
  putLe32(t+28,wmiTlvHeader(18,0));
  return total;
}

// Linux ath11k_wmi_mgmt_send / qwz_wmi_mgmt_send. Frame lives in a retained
// RO DMA slot. The inline prefix length excludes padding, unlike the CE size.
static inline size_t buildMgmtSend(uint8_t *out, size_t cap, uint32_t desc,
                                   uint32_t addr, const uint8_t *frame, size_t len) {
  const size_t n=len>64?64:len, total=44+align4(n);
  if(!out || !frame || !addr || len<24 || len>2048 || cap<total) return 0;
  for(size_t i=0;i<total;i++) out[i]=0;
  putLe32(out,0x7008);
  putLe32(out+4,wmiTlvHeader(422,32));
  putLe32(out+12,desc);
  putLe32(out+20,addr);
  putLe32(out+28,uint32_t(len));
  putLe32(out+32,uint32_t(n));
  putLe32(out+40,wmiTlvHeader(kWmiTagArrayByte,uint16_t(n)));
  for(size_t i=0;i<n;i++) out[44+i]=frame[i];
  return total;
}

static inline size_t buildInstallKeyCmd(uint8_t *out, size_t cap,
                                        uint32_t id, const uint8_t peer[6],
                                        uint32_t idx, uint32_t flags,
                                        uint32_t cipher, const uint8_t *key, size_t len,
                                        uint64_t rsc=0) {
  if (!out || !peer || !key || cap<128 || cipher!=kWmiCipherAesCcm || len!=16 ||
      flags>1 || idx>3 || (flags==0)!=(idx==0) || (rsc>>48)) return 0;
  for(unsigned i=0;i<128;i++) out[i]=0;
  putLe32(out,kWmiCmdVdevInstallKey);
  auto *t=out+4;
  putLe32(t,wmiTlvHeader(kWmiTagVdevInstallKeyCmd,100));
  putLe32(t+4,id);
  packWmiMacAddr(t+8,peer);
  putLe32(t+16,idx);
  putLe32(t+20,flags);
  putLe32(t+24,cipher);
  putLe32(t+28,uint32_t(rsc));
  putLe32(t+32,uint32_t(rsc>>32));
  putLe32(t+84,16);
  putLe32(t+104,wmiTlvHeader(kWmiTagArrayByte,16));
  for(unsigned i=0;i<16;i++) t[108+i]=key[i];
  return 128;
}

struct TclTxParams {
  uint64_t dmaIova;
  uint32_t cookieId; // 21-bit host descriptor ID
  uint16_t dataLen;
  HalTclEncap encap;
  HalEncryptType encrypt;
  uint8_t tid;
  uint8_t ringId;
  bool ip4Cksum;
  bool tcpUdp4Cksum;
  bool toFw;
};

static inline HalTclDataCmd packTclDataCmd(const TclTxParams &p, uint8_t loopingCount) {
  HalTclDataCmd cmd{};
  cmd.bufAddrLow = static_cast<uint32_t>(p.dmaIova & 0xFFFFFFFFu);
  const uint32_t hi8 = static_cast<uint32_t>((p.dmaIova >> 32) & 0xFFu);
  const uint32_t cookie = (p.cookieId & 0x1FFFFFu) << 11;
  cmd.bufAddrHighAndCookie = hi8 | (3u << 8) | cookie; // HAL_RX_BUF_RBM_SW0_BM

  // INFO0: desc_type=0 (buffer), encap [3:2], encrypt [7:4], search_type=0 (normal)
  cmd.info0 = ((static_cast<uint32_t>(p.encap) & 0x3u) << 2) |
              ((static_cast<uint32_t>(p.encrypt) & 0xFu) << 4);

  // INFO1: data_len [15:0], checksum enables [16..20], to_fw [21]
  uint32_t info1 = static_cast<uint32_t>(p.dataLen);
  if (p.ip4Cksum) info1 |= (1u << 16);
  if (p.tcpUdp4Cksum) info1 |= (1u << 17) | (1u << 19);
  if (p.toFw) info1 |= (1u << 21);
  cmd.info1 = info1;

  // INFO2: tid_overwrite [21], tid [25:22]
  cmd.info2 = (1u << 21) | ((static_cast<uint32_t>(p.tid) & 0xFu) << 22);
  cmd.info3 = 0u;
  // INFO4: ring_id [27:20], looping_count [31:28] (1..15)
  const uint32_t loop = static_cast<uint32_t>(loopingCount & 0xFu);
  cmd.info4 = ((static_cast<uint32_t>(p.ringId) & 0xFFu) << 20) | (loop << 28);
  return cmd;
}

template <size_t RingSize>
struct TclTxRing {
  static_assert((RingSize & (RingSize - 1)) == 0 && RingSize >= 4,
                "RingSize must be power of two >= 4");
  HalTclDataCmd entries[RingSize]{};
  uint32_t hp = 0;
  uint32_t tp = 0;
  uint8_t loopingCount = 1; // ath11k starts looping_count at 1, wraps 15 -> 1
  uint64_t submitted = 0;
  uint64_t completed = 0;
  uint64_t ringFullDrops = 0;

  void reset() {
    hp = 0;
    tp = 0;
    loopingCount = 1;
    submitted = 0;
    completed = 0;
    ringFullDrops = 0;
  }

  size_t pending() const {
    return (hp >= tp) ? (hp - tp) : (RingSize - tp + hp);
  }

  bool submit(const TclTxParams &p, uint32_t *outSlot = nullptr) {
    const uint32_t nextHp = (hp + 1u) & static_cast<uint32_t>(RingSize - 1u);
    if (nextHp == tp) {
      ++ringFullDrops;
      return false;
    }
    entries[hp] = packTclDataCmd(p, loopingCount);
    if (outSlot) *outSlot = hp;
    hp = nextHp;
    if (hp == 0) {
      loopingCount = static_cast<uint8_t>(loopingCount == 15u ? 1u : loopingCount + 1u);
    }
    ++submitted;
    return true;
  }

  size_t reap(uint32_t newTp) {
    if (newTp >= RingSize) return 0;
    size_t n = 0;
    while (tp != newTp) {
      tp = (tp + 1u) & static_cast<uint32_t>(RingSize - 1u);
      ++n;
    }
    completed += n;
    return n;
  }
};

// --- 802.3 Ethernet <-> 802.11 Data + RFC1042 LLC/SNAP Conversion ---
// Converts a macOS IOEthernetController 802.3 frame (14 B header + payload)
// into a STA->AP (ToDS=1) 802.11 Data frame with RFC1042 SNAP header.
static inline size_t ethToDot11Snap(const uint8_t *ethFrame, size_t ethLen,
                                    const uint8_t bssid[6],
                                    uint16_t seqNum, bool protectedFrame,
                                    uint8_t *outDot11, size_t outCap) {
  if (!ethFrame || !bssid || !outDot11 || ethLen < kEthHeaderBytes) return 0;
  const size_t payloadLen = ethLen - kEthHeaderBytes;
  const size_t total = kDot11DataHdrBytes + kLlcSnapBytes + payloadLen;
  if (total > outCap || total > kMaxFrameBytes) return 0;

  // Frame Control: Data (type=2, subtype=0), ToDS=1 (0x0100), Protected (0x4000)
  uint16_t fc = 0x0108u; // version=0, type=2(Data), subtype=0, ToDS=1
  if (protectedFrame) fc |= 0x4000u;
  putLe16(outDot11 + 0, fc);
  putLe16(outDot11 + 2, 0u); // Duration filled by HW

  // Addr1 = BSSID, Addr2 = SA (ethFrame+6), Addr3 = DA (ethFrame+0)
  for (size_t i = 0; i < 6; ++i) {
    outDot11[4 + i] = bssid[i];
    outDot11[10 + i] = ethFrame[6 + i];
    outDot11[16 + i] = ethFrame[0 + i];
  }
  putLe16(outDot11 + 22, static_cast<uint16_t>((seqNum & 0x0FFFu) << 4));

  // RFC1042 LLC/SNAP: AA AA 03 00 00 00 <EtherType BE16>
  outDot11[24] = 0xAAu;
  outDot11[25] = 0xAAu;
  outDot11[26] = 0x03u;
  outDot11[27] = 0x00u;
  outDot11[28] = 0x00u;
  outDot11[29] = 0x00u;
  outDot11[30] = ethFrame[12];
  outDot11[31] = ethFrame[13];

  for (size_t i = 0; i < payloadLen; ++i) {
    outDot11[32 + i] = ethFrame[kEthHeaderBytes + i];
  }
  return total;
}

// Converts an AP->STA (FromDS=1) 802.11 Data + RFC1042 SNAP frame back to 802.3.
static inline size_t dot11SnapToEth(const uint8_t *dot11, size_t dot11Len,
                                    uint8_t *outEth, size_t outCap) {
  if (!dot11 || !outEth || dot11Len < kDot11DataHdrBytes + kLlcSnapBytes) return 0;
  const uint16_t fc = static_cast<uint16_t>(dot11[0] | (static_cast<uint16_t>(dot11[1]) << 8));
  const uint8_t type = static_cast<uint8_t>((fc >> 2) & 0x3u);
  const uint8_t subtype = static_cast<uint8_t>((fc >> 4) & 0xFu);
  const bool fromDs = (fc & 0x0200u) != 0;
  const bool toDs = (fc & 0x0100u) != 0;
  if (type != 2u || !fromDs || toDs) return 0;

  // Handle QoS Data (subtype bit 3 set -> +2 bytes QoS control).
  const size_t hdrLen = kDot11DataHdrBytes + ((subtype & 0x08u) ? 2u : 0u);
  if (dot11Len < hdrLen + kLlcSnapBytes) return 0;

  const uint8_t *llc = dot11 + hdrLen;
  if (llc[0] != 0xAAu || llc[1] != 0xAAu || llc[2] != 0x03u ||
      llc[3] != 0x00u || llc[4] != 0x00u || llc[5] != 0x00u) {
    return 0;
  }

  const size_t payloadLen = dot11Len - hdrLen - kLlcSnapBytes;
  const size_t ethTotal = kEthHeaderBytes + payloadLen;
  if (ethTotal > outCap || ethTotal > kMaxFrameBytes) return 0;

  // FromDS=1: Addr1 = DA, Addr2 = BSSID, Addr3 = SA
  for (size_t i = 0; i < 6; ++i) {
    outEth[0 + i] = dot11[4 + i];
    outEth[6 + i] = dot11[16 + i];
  }
  outEth[12] = llc[6];
  outEth[13] = llc[7];
  for (size_t i = 0; i < payloadLen; ++i) {
    outEth[14 + i] = llc[8 + i];
  }
  return ethTotal;
}

// --- WPA2 4-Way Handshake EAPOL-Key Inspector (IEEE 802.1X / 802.11i) ---
enum class EapolMsgKind : uint8_t {
  NotEapol = 0,
  Msg1     = 1, // AP -> STA: Pairwise + Ack, no MIC
  Msg2     = 2, // STA -> AP: Pairwise + MIC, no Ack, no Secure
  Msg3     = 3, // AP -> STA: Pairwise + Ack + MIC + Install + Secure
  Msg4     = 4, // STA -> AP: Pairwise + MIC + Secure, no Ack
  GroupKey = 5, // AP -> STA: Group (not Pairwise) + Ack + MIC + Secure
  Unknown  = 6,
};

struct EapolKeyInfo {
  EapolMsgKind kind;
  uint8_t descriptorType;
  uint16_t keyInfo;
  uint16_t keyLen;
  uint64_t replayCounter;
  uint16_t keyDataLen;
};

static inline bool parseEapolKeyFromEth(const uint8_t *ethFrame, size_t ethLen,
                                        EapolKeyInfo &out) {
  out = EapolKeyInfo{};
  if (!ethFrame || ethLen < kEthHeaderBytes + 99u) return false;
  if (getBe16(ethFrame + 12) != kEtherTypeEapol) return false;

  const uint8_t *eapol = ethFrame + kEthHeaderBytes;
  const size_t eapolLen = ethLen - kEthHeaderBytes;
  // 802.1X header: version(1), type=3(EAPOL-Key), bodyLen(2)
  if (eapol[1] != 3u) return false;
  const uint16_t bodyLen = getBe16(eapol + 2);
  if (static_cast<size_t>(bodyLen) + 4u > eapolLen || bodyLen < 95u) return false;

  const uint8_t *kd = eapol + 4;
  out.descriptorType = kd[0]; // 2 = RSN (WPA2)
  out.keyInfo = getBe16(kd + 1);
  out.keyLen = getBe16(kd + 3);
  uint64_t rc = 0;
  for (size_t i = 0; i < 8; ++i) rc = (rc << 8) | kd[5 + i];
  out.replayCounter = rc;
  out.keyDataLen = getBe16(kd + 93);
  if (95u + static_cast<size_t>(out.keyDataLen) > bodyLen) return false;

  const bool pairwise = (out.keyInfo & (1u << 3)) != 0;
  const bool install  = (out.keyInfo & (1u << 6)) != 0;
  const bool ack      = (out.keyInfo & (1u << 7)) != 0;
  const bool mic      = (out.keyInfo & (1u << 8)) != 0;
  const bool secure   = (out.keyInfo & (1u << 9)) != 0;

  if (pairwise && ack && !mic) {
    out.kind = EapolMsgKind::Msg1;
  } else if (pairwise && !ack && mic && !secure) {
    out.kind = EapolMsgKind::Msg2;
  } else if (pairwise && ack && mic && install && secure) {
    out.kind = EapolMsgKind::Msg3;
  } else if (pairwise && !ack && mic && secure) {
    out.kind = EapolMsgKind::Msg4;
  } else if (!pairwise && ack && mic && secure) {
    out.kind = EapolMsgKind::GroupKey;
  } else {
    out.kind = EapolMsgKind::Unknown;
  }
  return true;
}

// --- W6 STA Connection & Data-Plane Session State Machine ---
enum class W6State : uint8_t {
  Idle        = 0,
  VdevCreated = 1,
  PeerCreated = 2,
  VdevStarted = 3,
  Associated  = 4,
  Eapol4Way   = 5,
  Connected   = 6,
};

struct W6Session {
  W6State state = W6State::Idle;
  uint32_t vdevId = 0;
  uint32_t pdevId = 0;
  uint32_t assocId = 0;
  uint32_t freqMhz = 0;
  bool wpa2Enabled = false;
  bool ptkInstalled = false;
  bool gtkInstalled = false;
  uint8_t localMac[6]{};
  uint8_t bssid[6]{};
  uint16_t txSeq = 0;
  TclTxRing<64> tclRing{};

  void init(uint32_t vdev, uint32_t pdev, const uint8_t mac[6]) {
    state = W6State::Idle;
    vdevId = vdev;
    pdevId = pdev;
    assocId = 0;
    freqMhz = 0;
    wpa2Enabled = false;
    ptkInstalled = false;
    gtkInstalled = false;
    txSeq = 0;
    for (size_t i = 0; i < 6; ++i) {
      localMac[i] = mac ? mac[i] : 0;
      bssid[i] = 0;
    }
    tclRing.reset();
  }

  size_t beginVdevCreate(uint8_t *cmdBuf, size_t cap) {
    if (state != W6State::Idle) return 0;
    const size_t n = buildVdevCreateCmd(cmdBuf, cap, vdevId, pdevId, localMac);
    if (n) state = W6State::VdevCreated;
    return n;
  }

  // WCN6855 hw2.1 vdev_start_delay: queue PEER_CREATE first.
  size_t beginConnect(uint8_t *cmdBuf, size_t cap, const uint8_t targetBssid[6],
                      uint32_t channelFreqMhz, bool useWpa2) {
    if (state != W6State::VdevCreated || !targetBssid) return 0;
    const auto n=buildPeerCreateCmd(cmdBuf,cap,vdevId,targetBssid);
    if (!n) return 0;
    for (size_t i=0;i<6;i++) bssid[i]=targetBssid[i];
    freqMhz=channelFreqMhz;
    wpa2Enabled=useWpa2;
    state=W6State::PeerCreated;
    return n;
  }

  size_t startPeerVdev(uint8_t *cmdBuf, size_t cap, const uint8_t *ssid, size_t len) {
    if (state!=W6State::PeerCreated) return 0;
    const auto n=buildVdevStartCmd(cmdBuf,cap,vdevId,freqMhz,freqMhz,0,ssid,len);
    if (n) state=W6State::VdevStarted;
    return n;
  }

  size_t onAssocComplete(uint8_t *cmdBuf, size_t cap, uint32_t aid,
                         uint32_t peerFlags, uint32_t phymode, uint32_t nss) {
    if (state != W6State::VdevStarted || aid == 0u) return 0;
    assocId = aid;
    const size_t n = buildPeerAssocCmd(cmdBuf, cap, vdevId, bssid, assocId,
                                       peerFlags, phymode, nss);
    if (n) state = wpa2Enabled ? W6State::Eapol4Way : W6State::Associated;
    return n;
  }

  size_t installPtk(uint8_t *cmdBuf, size_t cap, const uint8_t key[16]) {
    if (state != W6State::Eapol4Way || !key) return 0;
    const size_t n = buildInstallKeyCmd(cmdBuf, cap, vdevId, bssid, 0u,
                                        kWmiKeyFlagPairwise, kWmiCipherAesCcm,
                                        key, 16u);
    if (n) ptkInstalled = true;
    return n;
  }

  size_t installGtk(uint8_t *cmdBuf, size_t cap, uint32_t keyIdx, const uint8_t key[16]) {
    if (state != W6State::Eapol4Way || !key || keyIdx == 0u || keyIdx > 3u) return 0;
    const size_t n = buildInstallKeyCmd(cmdBuf, cap, vdevId, bssid, keyIdx,
                                        kWmiKeyFlagGroup, kWmiCipherAesCcm,
                                        key, 16u);
    if (n) gtkInstalled = true;
    return n;
  }

  size_t bringUp(uint8_t *cmdBuf, size_t cap) {
    if (state == W6State::Eapol4Way && !(ptkInstalled && gtkInstalled)) return 0;
    if (state != W6State::Associated && state != W6State::Eapol4Way) return 0;
    const size_t n = buildVdevUpCmd(cmdBuf, cap, vdevId, assocId, bssid);
    if (n) state = W6State::Connected;
    return n;
  }

  bool canSendDataFrame(uint16_t etherType) const {
    if (state == W6State::Connected) return true;
    // Allow unencrypted EAPOL frames during 4-way handshake.
    return state == W6State::Eapol4Way && etherType == kEtherTypeEapol;
  }

  bool enqueueEthTx(uint64_t dmaIova, uint32_t cookieId, uint16_t ethLen,
                    uint16_t etherType, uint8_t tid = 0u, uint32_t *outSlot = nullptr) {
    if (!canSendDataFrame(etherType) || ethLen < kEthHeaderBytes || ethLen > kMaxFrameBytes) {
      return false;
    }
    TclTxParams p{};
    p.dmaIova = dmaIova;
    p.cookieId = cookieId;
    p.dataLen = ethLen;
    p.encap = HalTclEncap::Ethernet;
    p.encrypt = (wpa2Enabled && state == W6State::Connected) ? HalEncryptType::Ccmp128
                                                             : HalEncryptType::Open;
    p.tid = tid;
    p.ringId = 0u;
    p.ip4Cksum = (etherType == kEtherTypeIpv4);
    p.tcpUdp4Cksum = (etherType == kEtherTypeIpv4);
    p.toFw = (etherType == kEtherTypeEapol);
    ++txSeq;
    return tclRing.submit(p, outSlot);
  }

  size_t disconnect(uint8_t *cmdBuf, size_t cap) {
    if (state == W6State::Idle || state == W6State::VdevCreated) return 0;
    const size_t n = buildVdevDownCmd(cmdBuf, cap, vdevId);
    if (n) {
      state = W6State::VdevCreated;
      assocId = 0;
      ptkInstalled = false;
      gtkInstalled = false;
    }
    return n;
  }
};

} // namespace GkWifiData
