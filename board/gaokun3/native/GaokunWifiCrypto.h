// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 WCN6855 WPA2-PSK (IEEE 802.11i) Freestanding Cryptographic Engine.
// Pure freestanding C++17 (no STL, no OpenSSL, no exceptions, no RTTI):
//   - SHA-1 (RFC 3174) & HMAC-SHA1 (RFC 2104)
//   - PBKDF2-HMAC-SHA1 (4096 rounds -> 32-byte PMK, IEEE 802.11i / RFC 6070)
//   - IEEE 802.11i PRF-384 (PMK -> 48-byte PTK: KCK[16] + KEK[16] + TK[16])
//   - EAPOL-Key MIC-128 (HMAC-SHA1 truncated to 16 bytes)
//   - AES-128 block cipher & RFC 3394 AES Key Unwrap (for GTK in EAPOL M3)
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace GkWifiCrypto {

constexpr size_t kSha1DigestBytes   = 20u;
constexpr size_t kSha1BlockBytes    = 64u;
constexpr size_t kPmkBytes          = 32u;
constexpr size_t kPtkBytes          = 48u; // KCK(16) + KEK(16) + TK(16)
constexpr size_t kMicBytes          = 16u;
constexpr size_t kAes128BlockBytes  = 16u;
constexpr size_t kAes128KeyBytes    = 16u;
constexpr uint32_t kWpa2Pbkdf2Iters = 4096u;

static inline void secureZero(void *ptr, size_t len) {
  volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
  for (size_t i = 0; i < len; ++i) p[i] = 0;
}

static inline bool constTimeEq(const uint8_t *a, const uint8_t *b, size_t len) {
  uint8_t diff = 0;
  for (size_t i = 0; i < len; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
  return diff == 0;
}

static inline uint32_t rotl32(uint32_t x, unsigned n) {
  return (x << n) | (x >> (32u - n));
}

static inline uint32_t loadBe32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

static inline void storeBe32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  p[3] = static_cast<uint8_t>(v & 0xFFu);
}

static inline uint64_t loadBe64(const uint8_t *p) {
  return (static_cast<uint64_t>(loadBe32(p)) << 32) | loadBe32(p + 4);
}

static inline void storeBe64(uint8_t *p, uint64_t v) {
  storeBe32(p, static_cast<uint32_t>(v >> 32));
  storeBe32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

// --- SHA-1 (RFC 3174) ---
struct Sha1Ctx {
  uint32_t state[5]{};
  uint64_t totalBytes = 0;
  uint8_t buf[kSha1BlockBytes]{};
  size_t bufLen = 0;

  void init() {
    state[0] = 0x67452301u;
    state[1] = 0xEFCDAB89u;
    state[2] = 0x98BADCFEu;
    state[3] = 0x10325476u;
    state[4] = 0xC3D2E1F0u;
    totalBytes = 0;
    bufLen = 0;
  }

  void compress(const uint8_t block[kSha1BlockBytes]) {
    uint32_t w[80];
    for (size_t i = 0; i < 16; ++i) w[i] = loadBe32(block + i * 4u);
    for (size_t i = 16; i < 80; ++i) {
      w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (size_t i = 0; i < 80; ++i) {
      uint32_t f = 0, k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCu;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6u;
      }
      const uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rotl32(b, 30);
      b = a;
      a = temp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    secureZero(w, sizeof(w));
  }

  void update(const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    totalBytes += len;
    size_t off = 0;
    if (bufLen > 0) {
      while (off < len && bufLen < kSha1BlockBytes) buf[bufLen++] = data[off++];
      if (bufLen == kSha1BlockBytes) {
        compress(buf);
        bufLen = 0;
      }
    }
    while (off + kSha1BlockBytes <= len) {
      compress(data + off);
      off += kSha1BlockBytes;
    }
    while (off < len) buf[bufLen++] = data[off++];
  }

  void finalize(uint8_t digest[kSha1DigestBytes]) {
    const uint64_t totalBits = totalBytes * 8ULL;
    buf[bufLen++] = 0x80u;
    if (bufLen > 56u) {
      while (bufLen < kSha1BlockBytes) buf[bufLen++] = 0;
      compress(buf);
      bufLen = 0;
    }
    while (bufLen < 56u) buf[bufLen++] = 0;
    storeBe64(buf + 56u, totalBits);
    compress(buf);
    for (size_t i = 0; i < 5; ++i) storeBe32(digest + i * 4u, state[i]);
    secureZero(buf, sizeof(buf));
    secureZero(state, sizeof(state));
  }
};

static inline void sha1(const uint8_t *data, size_t len, uint8_t out[kSha1DigestBytes]) {
  Sha1Ctx ctx{};
  ctx.init();
  ctx.update(data, len);
  ctx.finalize(out);
}

// --- HMAC-SHA1 (RFC 2104) ---
static inline void hmacSha1(const uint8_t *key, size_t keyLen,
                            const uint8_t *msg, size_t msgLen,
                            uint8_t out[kSha1DigestBytes]) {
  uint8_t kBlock[kSha1BlockBytes]{};
  if (keyLen > kSha1BlockBytes) {
    sha1(key, keyLen, kBlock);
  } else if (key && keyLen > 0) {
    for (size_t i = 0; i < keyLen; ++i) kBlock[i] = key[i];
  }

  uint8_t ipad[kSha1BlockBytes];
  uint8_t opad[kSha1BlockBytes];
  for (size_t i = 0; i < kSha1BlockBytes; ++i) {
    ipad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x36u);
    opad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x5Cu);
  }

  uint8_t inner[kSha1DigestBytes];
  Sha1Ctx ctx{};
  ctx.init();
  ctx.update(ipad, kSha1BlockBytes);
  ctx.update(msg, msgLen);
  ctx.finalize(inner);

  ctx.init();
  ctx.update(opad, kSha1BlockBytes);
  ctx.update(inner, kSha1DigestBytes);
  ctx.finalize(out);

  secureZero(kBlock, sizeof(kBlock));
  secureZero(ipad, sizeof(ipad));
  secureZero(opad, sizeof(opad));
  secureZero(inner, sizeof(inner));
}

// --- PBKDF2-HMAC-SHA1 (IEEE 802.11i WPA2-PSK -> 32-byte PMK) ---
static inline bool pbkdf2Sha1(const uint8_t *passphrase, size_t passLen,
                              const uint8_t *salt, size_t saltLen,
                              uint32_t iterations,
                              uint8_t *out, size_t outLen) {
  if (!passphrase || !salt || !out || iterations == 0 || outLen == 0 || saltLen > 64u) {
    return false;
  }
  uint8_t saltAndIdx[68]{};
  for (size_t i = 0; i < saltLen; ++i) saltAndIdx[i] = salt[i];

  size_t written = 0;
  uint32_t blockIdx = 1;
  uint8_t u[kSha1DigestBytes]{};
  uint8_t t[kSha1DigestBytes]{};

  while (written < outLen) {
    storeBe32(saltAndIdx + saltLen, blockIdx);
    hmacSha1(passphrase, passLen, saltAndIdx, saltLen + 4u, u);
    for (size_t i = 0; i < kSha1DigestBytes; ++i) t[i] = u[i];

    for (uint32_t iter = 1; iter < iterations; ++iter) {
      hmacSha1(passphrase, passLen, u, kSha1DigestBytes, u);
      for (size_t i = 0; i < kSha1DigestBytes; ++i) t[i] ^= u[i];
    }
    const size_t take = (outLen - written < kSha1DigestBytes) ? (outLen - written) : kSha1DigestBytes;
    for (size_t i = 0; i < take; ++i) out[written + i] = t[i];
    written += take;
    ++blockIdx;
  }

  secureZero(saltAndIdx, sizeof(saltAndIdx));
  secureZero(u, sizeof(u));
  secureZero(t, sizeof(t));
  return true;
}

static inline bool deriveWpa2Pmk(const uint8_t *passphrase, size_t passLen,
                                 const uint8_t *ssid, size_t ssidLen,
                                 uint8_t outPmk[kPmkBytes]) {
  if (passLen < 8u || passLen > 63u || ssidLen == 0 || ssidLen > 32u) return false;
  return pbkdf2Sha1(passphrase, passLen, ssid, ssidLen, kWpa2Pbkdf2Iters, outPmk, kPmkBytes);
}

// --- IEEE 802.11i PRF-384 (PMK -> 48-byte PTK: KCK[16] + KEK[16] + TK[16]) ---
struct PtkKeys {
  uint8_t kck[16];
  uint8_t kek[16];
  uint8_t tk[16];
};

static inline int cmpBytes(const uint8_t *a, const uint8_t *b, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (a[i] != b[i]) return (a[i] < b[i]) ? -1 : 1;
  }
  return 0;
}

static inline void deriveWpa2Ptk(const uint8_t pmk[kPmkBytes],
                                 const uint8_t aa[6], const uint8_t spa[6],
                                 const uint8_t anonce[32], const uint8_t snonce[32],
                                 PtkKeys &outPtk) {
  // Label: "Pairwise key expansion\0" (23 bytes) + min/max MAC (12) + min/max Nonce (64) + counter (1) = 100 bytes
  static constexpr char kLabel[] = "Pairwise key expansion";
  constexpr size_t kLabelLen = 22u;
  uint8_t msg[kLabelLen + 1u + 12u + 64u + 1u]{};
  for (size_t i = 0; i < kLabelLen; ++i) msg[i] = static_cast<uint8_t>(kLabel[i]);
  msg[kLabelLen] = 0u;

  size_t off = kLabelLen + 1u;
  const bool aaFirst = (cmpBytes(aa, spa, 6) < 0);
  for (size_t i = 0; i < 6; ++i) {
    msg[off + i]      = aaFirst ? aa[i] : spa[i];
    msg[off + 6 + i]  = aaFirst ? spa[i] : aa[i];
  }
  off += 12u;

  const bool anFirst = (cmpBytes(anonce, snonce, 32) < 0);
  for (size_t i = 0; i < 32; ++i) {
    msg[off + i]       = anFirst ? anonce[i] : snonce[i];
    msg[off + 32 + i]  = anFirst ? snonce[i] : anonce[i];
  }
  off += 64u;

  uint8_t raw[60]{}; // 3 * 20 bytes -> take first 48 bytes
  for (uint8_t counter = 0; counter < 3u; ++counter) {
    msg[off] = counter;
    hmacSha1(pmk, kPmkBytes, msg, off + 1u, raw + counter * kSha1DigestBytes);
  }
  for (size_t i = 0; i < 16; ++i) {
    outPtk.kck[i] = raw[i];
    outPtk.kek[i] = raw[16 + i];
    outPtk.tk[i]  = raw[32 + i];
  }
  secureZero(msg, sizeof(msg));
  secureZero(raw, sizeof(raw));
}

// Compute 16-byte WPA2 EAPOL-Key MIC (HMAC-SHA1-128 over EAPOL frame with MIC zeroed).
static inline void computeEapolMic128(const uint8_t kck[16],
                                      const uint8_t *eapolFrame, size_t eapolLen,
                                      uint8_t outMic[kMicBytes]) {
  uint8_t digest[kSha1DigestBytes]{};
  hmacSha1(kck, 16u, eapolFrame, eapolLen, digest);
  for (size_t i = 0; i < kMicBytes; ++i) outMic[i] = digest[i];
  secureZero(digest, sizeof(digest));
}

// --- Compact AES-128 Decryption & RFC 3394 AES Key Unwrap (for GTK in EAPOL M3) ---
namespace detail {

static constexpr uint8_t kSbox[256] = {
  0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
  0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
  0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
  0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
  0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
  0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
  0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
  0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
  0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
  0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
  0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
  0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
  0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
  0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
  0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
  0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
};

static constexpr uint8_t kInvSbox[256] = {
  0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
  0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
  0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
  0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
  0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
  0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
  0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
  0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
  0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
  0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
  0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
  0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
  0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
  0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
  0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
  0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
};

static inline uint8_t xtime(uint8_t x) {
  return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1Bu : 0x00u));
}

static inline uint8_t gfMul(uint8_t a, uint8_t b) {
  uint8_t p = 0;
  for (int i = 0; i < 8; ++i) {
    if (b & 1u) p ^= a;
    a = xtime(a);
    b >>= 1;
  }
  return p;
}

static inline void aes128KeyExpand(const uint8_t key[16], uint8_t rk[176]) {
  static constexpr uint8_t kRcon[10] = {0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36};
  for (size_t i = 0; i < 16; ++i) rk[i] = key[i];
  for (size_t r = 0; r < 10; ++r) {
    const uint8_t *prev = rk + r * 16u;
    uint8_t *cur = rk + (r + 1u) * 16u;
    cur[0] = static_cast<uint8_t>(prev[0] ^ kSbox[prev[13]] ^ kRcon[r]);
    cur[1] = static_cast<uint8_t>(prev[1] ^ kSbox[prev[14]]);
    cur[2] = static_cast<uint8_t>(prev[2] ^ kSbox[prev[15]]);
    cur[3] = static_cast<uint8_t>(prev[3] ^ kSbox[prev[12]]);
    for (size_t i = 4; i < 16; ++i) cur[i] = static_cast<uint8_t>(prev[i] ^ cur[i - 4]);
  }
}

static inline void aes128DecryptBlock(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
  uint8_t s[16];
  for (size_t i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(in[i] ^ rk[160 + i]);

  for (int r = 9; r >= 0; --r) {
    // InvShiftRows
    uint8_t t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
    t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
    t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;

    // InvSubBytes + AddRoundKey
    const uint8_t *k = rk + static_cast<size_t>(r) * 16u;
    for (size_t i = 0; i < 16; ++i) s[i] = static_cast<uint8_t>(kInvSbox[s[i]] ^ k[i]);

    if (r > 0) {
      // InvMixColumns
      for (size_t c = 0; c < 4; ++c) {
        const size_t o = c * 4u;
        const uint8_t s0 = s[o], s1 = s[o + 1], s2 = s[o + 2], s3 = s[o + 3];
        s[o + 0] = static_cast<uint8_t>(gfMul(s0,14)^gfMul(s1,11)^gfMul(s2,13)^gfMul(s3,9));
        s[o + 1] = static_cast<uint8_t>(gfMul(s0,9)^gfMul(s1,14)^gfMul(s2,11)^gfMul(s3,13));
        s[o + 2] = static_cast<uint8_t>(gfMul(s0,13)^gfMul(s1,9)^gfMul(s2,14)^gfMul(s3,11));
        s[o + 3] = static_cast<uint8_t>(gfMul(s0,11)^gfMul(s1,13)^gfMul(s2,9)^gfMul(s3,14));
      }
    }
  }
  for (size_t i = 0; i < 16; ++i) out[i] = s[i];
  secureZero(s, sizeof(s));
}

} // namespace detail

// RFC 3394 AES-128 Key Unwrap.
// `cipherLen` must be a multiple of 8 and >= 24 (n >= 2 64-bit blocks + 8-byte IV).
// Writes `cipherLen - 8` plaintext bytes into `outPlain` and verifies IV == 0xA6A6A6A6A6A6A6A6.
static inline bool aes128KeyUnwrap(const uint8_t kek[kAes128KeyBytes],
                                   const uint8_t *cipher, size_t cipherLen,
                                   uint8_t *outPlain, size_t outCap) {
  if (!kek || !cipher || !outPlain || cipherLen < 24u || (cipherLen % 8u) != 0) return false;
  const size_t n = (cipherLen / 8u) - 1u;
  if (n > 16u || outCap < n * 8u) return false;

  uint8_t rk[176]{};
  detail::aes128KeyExpand(kek, rk);

  uint64_t a = loadBe64(cipher);
  uint64_t r[16]{};
  for (size_t i = 0; i < n; ++i) r[i] = loadBe64(cipher + (i + 1u) * 8u);

  uint8_t bIn[16]{};
  uint8_t bOut[16]{};
  for (int j = 5; j >= 0; --j) {
    for (size_t i = n; i >= 1; --i) {
      const uint64_t t = static_cast<uint64_t>(n) * static_cast<uint64_t>(j) + static_cast<uint64_t>(i);
      storeBe64(bIn, a ^ t);
      storeBe64(bIn + 8, r[i - 1]);
      detail::aes128DecryptBlock(rk, bIn, bOut);
      a = loadBe64(bOut);
      r[i - 1] = loadBe64(bOut + 8);
    }
  }

  secureZero(rk, sizeof(rk));
  secureZero(bIn, sizeof(bIn));
  secureZero(bOut, sizeof(bOut));

  if (a != 0xA6A6A6A6A6A6A6A6ULL) {
    secureZero(r, sizeof(r));
    return false;
  }
  for (size_t i = 0; i < n; ++i) storeBe64(outPlain + i * 8u, r[i]);
  secureZero(r, sizeof(r));
  return true;
}

} // namespace GkWifiCrypto
