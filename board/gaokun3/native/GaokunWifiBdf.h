/*
 * GaokunWifiBdf.h — Zero-copy WCN6855 board-2.bin & regdb.bin container parser.
 *
 * Pure freestanding C++17 header (zero STL, zero heap allocation).
 * Grounded verbatim in Linux ath11k:
 *   - drivers/net/wireless/ath/ath11k/hw.h   (ATH11K_BOARD_MAGIC, BD_IE enums)
 *   - drivers/net/wireless/ath/ath11k/core.c (ath11k_core_parse_bd_ie_board,
 *                                             ath11k_core_fetch_board_data_api_n,
 *                                             ath11k_core_fetch_bdf,
 *                                             ath11k_core_fetch_regdb)
 *
 * Extracts the exact HW_GK3 ELF BDF payload and REGDB payload from p5:/WIFI_FW/board-2.bin
 * (or standalone p5:/WIFI_FW/regdb.bin) to feed GaokunWifiQmi::Session directly.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace GaokunWifiBdf {

static constexpr char kBoardMagic[] = "QCA-ATH11K-BOARD";
static constexpr size_t kBoardMagicRawLen = sizeof(kBoardMagic);          // 17 (includes NUL)
static constexpr size_t kBoardMagicAlignedLen = (kBoardMagicRawLen + 3U) & ~static_cast<size_t>(3U); // 20

enum BdIeType : uint32_t {
    BdIeBoard = 0U,
    BdIeRegdb = 1U,
};

enum BdSubIeType : uint32_t {
    BdSubIeName = 0U,
    BdSubIeData = 1U,
};

enum Status : int32_t {
    StatusOk = 0,
    StatusInvalidArg = -1,
    StatusBadMagic = -2,
    StatusTruncated = -3,
    StatusNotFound = -4,
    StatusOverflow = -5,
};

enum MatchLevel : uint8_t {
    MatchNone = 0U,
    MatchExactVariant = 1U,
    MatchFallbackNoVariant = 2U,
    MatchFallbackChipId = 3U,
    MatchFallbackBusOnly = 4U,
    MatchStandaloneRaw = 5U,
};

struct Query {
    uint16_t vendor = 0x17cbU;
    uint16_t device = 0x1103U;
    uint16_t subsystemVendor = 0x17cbU;
    uint16_t subsystemDevice = 0x0108U;
    uint32_t chipId = 18U;
    uint32_t boardId = 255U;
    const char *variant = "HW_GK3";
};

struct Slice {
    const uint8_t *data = nullptr;
    size_t len = 0U;
    bool isElf = false;
    MatchLevel matchLevel = MatchNone;
    char matchedName[200] = {};
};

namespace detail {

inline uint32_t readLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}

inline size_t cstrLen(const char *s, size_t maxLen) {
    if (!s) {
        return 0U;
    }
    size_t n = 0U;
    while (n < maxLen && s[n] != '\0') {
        ++n;
    }
    return n;
}

inline bool bytesEqual(const void *a, const void *b, size_t n) {
    const uint8_t *pa = static_cast<const uint8_t *>(a);
    const uint8_t *pb = static_cast<const uint8_t *>(b);
    for (size_t i = 0U; i < n; ++i) {
        if (pa[i] != pb[i]) {
            return false;
        }
    }
    return true;
}

inline bool align4Checked(size_t val, size_t *out) {
    if (val > (static_cast<size_t>(-1) - 3U)) {
        return false;
    }
    *out = (val + 3U) & ~static_cast<size_t>(3U);
    return true;
}

inline bool appendStr(char *dst, size_t cap, size_t *pos, const char *src) {
    if (!src) {
        return true;
    }
    while (*src != '\0') {
        if (*pos + 1U >= cap) {
            return false;
        }
        dst[*pos] = *src++;
        (*pos)++;
    }
    dst[*pos] = '\0';
    return true;
}

inline bool appendHex16(char *dst, size_t cap, size_t *pos, uint16_t v) {
    static constexpr char kHex[] = "0123456789abcdef";
    if (*pos + 4U >= cap) {
        return false;
    }
    dst[(*pos)++] = kHex[(v >> 12U) & 0xfU];
    dst[(*pos)++] = kHex[(v >> 8U) & 0xfU];
    dst[(*pos)++] = kHex[(v >> 4U) & 0xfU];
    dst[(*pos)++] = kHex[v & 0xfU];
    dst[*pos] = '\0';
    return true;
}

inline bool appendDec32(char *dst, size_t cap, size_t *pos, uint32_t v) {
    char tmp[12];
    size_t n = 0U;
    if (v == 0U) {
        tmp[n++] = '0';
    } else {
        while (v != 0U && n < sizeof(tmp)) {
            tmp[n++] = static_cast<char>('0' + (v % 10U));
            v /= 10U;
        }
    }
    if (*pos + n >= cap) {
        return false;
    }
    while (n > 0U) {
        dst[(*pos)++] = tmp[--n];
    }
    dst[*pos] = '\0';
    return true;
}

inline void copyName(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0U) {
        return;
    }
    size_t i = 0U;
    if (src) {
        while (src[i] != '\0' && i + 1U < cap) {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
}

} // namespace detail

inline bool detectBdfIsElf(const uint8_t *data, size_t len) {
    return data != nullptr && len >= 4U &&
           data[0] == 0x7fU && data[1] == static_cast<uint8_t>('E') &&
           data[2] == static_cast<uint8_t>('L') && data[3] == static_cast<uint8_t>('F');
}

inline size_t formatFullBoardName(const Query &q, bool withVariant, char *out, size_t outCap) {
    if (!out || outCap == 0U) {
        return 0U;
    }
    size_t pos = 0U;
    out[0] = '\0';
    if (!detail::appendStr(out, outCap, &pos, "bus=pci,vendor=") ||
        !detail::appendHex16(out, outCap, &pos, q.vendor) ||
        !detail::appendStr(out, outCap, &pos, ",device=") ||
        !detail::appendHex16(out, outCap, &pos, q.device) ||
        !detail::appendStr(out, outCap, &pos, ",subsystem-vendor=") ||
        !detail::appendHex16(out, outCap, &pos, q.subsystemVendor) ||
        !detail::appendStr(out, outCap, &pos, ",subsystem-device=") ||
        !detail::appendHex16(out, outCap, &pos, q.subsystemDevice) ||
        !detail::appendStr(out, outCap, &pos, ",qmi-chip-id=") ||
        !detail::appendDec32(out, outCap, &pos, q.chipId) ||
        !detail::appendStr(out, outCap, &pos, ",qmi-board-id=") ||
        !detail::appendDec32(out, outCap, &pos, q.boardId)) {
        out[0] = '\0';
        return 0U;
    }
    if (withVariant && q.variant != nullptr && q.variant[0] != '\0') {
        if (!detail::appendStr(out, outCap, &pos, ",variant=") ||
            !detail::appendStr(out, outCap, &pos, q.variant)) {
            out[0] = '\0';
            return 0U;
        }
    }
    return pos;
}

inline size_t formatChipIdBoardName(uint32_t chipId, char *out, size_t outCap) {
    if (!out || outCap == 0U) {
        return 0U;
    }
    size_t pos = 0U;
    out[0] = '\0';
    if (!detail::appendStr(out, outCap, &pos, "bus=pci,qmi-chip-id=") ||
        !detail::appendDec32(out, outCap, &pos, chipId)) {
        out[0] = '\0';
        return 0U;
    }
    return pos;
}

inline size_t formatBusOnlyBoardName(char *out, size_t outCap) {
    if (!out || outCap == 0U) {
        return 0U;
    }
    size_t pos = 0U;
    out[0] = '\0';
    if (!detail::appendStr(out, outCap, &pos, "bus=pci")) {
        out[0] = '\0';
        return 0U;
    }
    return pos;
}

/*
 * Parse inner sub-IEs of a single ATH11K_BD_IE_BOARD or ATH11K_BD_IE_REGDB entry.
 * Mirrors ath11k_core_parse_bd_ie_board() verbatim:
 *   Multiple NAME sub-IEs may precede a shared DATA sub-IE.
 */
inline Status parseBoardIeEntries(const uint8_t *buf, size_t bufLen,
                                  const char *targetName, size_t targetNameLen,
                                  Slice *out) {
    if (!buf || !targetName || targetNameLen == 0U || !out) {
        return StatusInvalidArg;
    }

    bool nameMatched = false;
    const uint8_t *p = buf;
    size_t rem = bufLen;

    while (rem > 8U) {
        const uint32_t subId = detail::readLe32(p);
        const uint32_t subLen = detail::readLe32(p + 4U);
        p += 8U;
        rem -= 8U;

        size_t alignedLen = 0U;
        if (!detail::align4Checked(static_cast<size_t>(subLen), &alignedLen)) {
            return StatusOverflow;
        }
        if (rem < alignedLen) {
            return StatusTruncated;
        }

        if (subId == BdSubIeName) {
            if (subLen == targetNameLen && detail::bytesEqual(p, targetName, targetNameLen)) {
                nameMatched = true;
            }
        } else if (subId == BdSubIeData) {
            if (nameMatched) {
                if (subLen == 0U) {
                    return StatusTruncated;
                }
                out->data = p;
                out->len = static_cast<size_t>(subLen);
                out->isElf = detectBdfIsElf(p, static_cast<size_t>(subLen));
                detail::copyName(out->matchedName, sizeof(out->matchedName), targetName);
                return StatusOk;
            }
        }

        p += alignedLen;
        rem -= alignedLen;
    }

    return StatusNotFound;
}

/*
 * Search a board-2.bin buffer for a specific boardname under outerIeId.
 * Mirrors ath11k_core_fetch_board_data_api_n().
 */
inline Status fetchFromBoard2(const uint8_t *board2Buf, size_t board2Len,
                              const char *targetName, BdIeType outerIeId,
                              Slice *out) {
    if (!board2Buf || !targetName || !out) {
        return StatusInvalidArg;
    }
    *out = Slice{};

    const size_t targetNameLen = detail::cstrLen(targetName, sizeof(out->matchedName));
    if (targetNameLen == 0U) {
        return StatusInvalidArg;
    }
    if (board2Len < kBoardMagicAlignedLen) {
        return StatusBadMagic;
    }
    if (!detail::bytesEqual(board2Buf, kBoardMagic, kBoardMagicRawLen)) {
        return StatusBadMagic;
    }

    const uint8_t *p = board2Buf + kBoardMagicAlignedLen;
    size_t rem = board2Len - kBoardMagicAlignedLen;

    while (rem > 8U) {
        const uint32_t ieId = detail::readLe32(p);
        const uint32_t ieLen = detail::readLe32(p + 4U);
        p += 8U;
        rem -= 8U;

        size_t alignedLen = 0U;
        if (!detail::align4Checked(static_cast<size_t>(ieLen), &alignedLen)) {
            return StatusOverflow;
        }
        if (rem < alignedLen) {
            return StatusTruncated;
        }

        if (ieId == static_cast<uint32_t>(outerIeId)) {
            const Status st = parseBoardIeEntries(p, static_cast<size_t>(ieLen),
                                                  targetName, targetNameLen, out);
            if (st == StatusOk) {
                return StatusOk;
            }
            if (st != StatusNotFound) {
                return st;
            }
        }

        p += alignedLen;
        rem -= alignedLen;
    }

    return StatusNotFound;
}

/*
 * Resolve BDF using upstream ath11k fallback order:
 *   1. Exact PCI + QMI + variant (e.g., variant=HW_GK3)
 *   2. PCI + QMI without variant
 *   3. bus=pci,qmi-chip-id=<chip_id>
 */
inline Status resolveBoardData(const uint8_t *board2Buf, size_t board2Len,
                               const Query &q, Slice *out) {
    if (!out) {
        return StatusInvalidArg;
    }
    *out = Slice{};

    char name[200] = {};
    if (q.variant != nullptr && q.variant[0] != '\0') {
        if (formatFullBoardName(q, true, name, sizeof(name)) > 0U) {
            const Status st = fetchFromBoard2(board2Buf, board2Len, name, BdIeBoard, out);
            if (st == StatusOk) {
                out->matchLevel = MatchExactVariant;
                return StatusOk;
            }
            if (st != StatusNotFound) {
                return st;
            }
        }
    }

    if (formatFullBoardName(q, false, name, sizeof(name)) > 0U) {
        const Status st = fetchFromBoard2(board2Buf, board2Len, name, BdIeBoard, out);
        if (st == StatusOk) {
            out->matchLevel = MatchFallbackNoVariant;
            return StatusOk;
        }
        if (st != StatusNotFound) {
            return st;
        }
    }

    if (formatChipIdBoardName(q.chipId, name, sizeof(name)) > 0U) {
        const Status st = fetchFromBoard2(board2Buf, board2Len, name, BdIeBoard, out);
        if (st == StatusOk) {
            out->matchLevel = MatchFallbackChipId;
            return StatusOk;
        }
        return st;
    }

    return StatusNotFound;
}

/*
 * Resolve REGDB using upstream ath11k fallback order:
 *   1. board-2.bin ATH11K_BD_IE_REGDB with full board name (with variant)
 *   2. board-2.bin ATH11K_BD_IE_REGDB with "bus=pci"
 *   3. Standalone regdb.bin raw buffer (e.g., p5:/WIFI_FW/regdb.bin)
 */
inline Status resolveRegdbData(const uint8_t *board2Buf, size_t board2Len,
                               const uint8_t *standaloneRegdbBuf, size_t standaloneRegdbLen,
                               const Query &q, Slice *out) {
    if (!out) {
        return StatusInvalidArg;
    }
    *out = Slice{};

    if (board2Buf != nullptr && board2Len >= kBoardMagicAlignedLen) {
        char name[200] = {};
        if (formatFullBoardName(q, true, name, sizeof(name)) > 0U) {
            const Status st = fetchFromBoard2(board2Buf, board2Len, name, BdIeRegdb, out);
            if (st == StatusOk) {
                out->matchLevel = MatchExactVariant;
                return StatusOk;
            }
            if (st != StatusNotFound && st != StatusBadMagic) {
                return st;
            }
        }
        if (formatBusOnlyBoardName(name, sizeof(name)) > 0U) {
            const Status st = fetchFromBoard2(board2Buf, board2Len, name, BdIeRegdb, out);
            if (st == StatusOk) {
                out->matchLevel = MatchFallbackBusOnly;
                return StatusOk;
            }
            if (st != StatusNotFound && st != StatusBadMagic) {
                return st;
            }
        }
    }

    if (standaloneRegdbBuf != nullptr && standaloneRegdbLen > 0U) {
        out->data = standaloneRegdbBuf;
        out->len = standaloneRegdbLen;
        out->isElf = false;
        out->matchLevel = MatchStandaloneRaw;
        detail::copyName(out->matchedName, sizeof(out->matchedName), "regdb.bin");
        return StatusOk;
    }

    return StatusNotFound;
}

} // namespace GaokunWifiBdf
