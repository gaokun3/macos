// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpDisplay.cpp: external display mode/hotplug/swap broker.

#include "GaokunDpDisplay.h"

namespace GaokunDp {
namespace {

bool validModeFields(const DpDisplayMode &m) {
    if (m.width == 0 || m.height == 0 || m.width > 8192 || m.height > 8192) return false;
    if (m.hTotal == 0 || m.vTotal == 0 || m.pixelClockKHz == 0) return false;
    if (m.hTotal < m.width || m.vTotal < m.height) return false;
    return true;
}

DpDisplayMode fromVideoMode(const DpVideoMode &v, bool preferred) {
    DpDisplayMode m{};
    m.width = v.hActive;
    m.height = v.vActive;
    m.hFrontPorch = v.hFrontPorch;
    m.hSyncWidth = v.hSyncWidth;
    m.hBackPorch = v.hBackPorch;
    m.hTotal = v.hTotal;
    m.vFrontPorch = v.vFrontPorch;
    m.vSyncWidth = v.vSyncWidth;
    m.vBackPorch = v.vBackPorch;
    m.vTotal = v.vTotal;
    m.pixelClockKHz = v.pixelClockKHz;
    m.hSyncPositive = v.hSyncPositive;
    m.vSyncPositive = v.vSyncPositive;
    m.interlaced = v.interlaced;
    m.preferred = preferred;
    if (v.refreshMilliHz != 0u) {
        m.refreshMilliHz = v.refreshMilliHz;
    } else if (m.hTotal != 0u && m.vTotal != 0u) {
        const uint64_t total = (uint64_t)m.hTotal * (uint64_t)m.vTotal;
        // kHz * 1,000,000 = milli-Hz·pixels-per-frame (pixel clock is in kHz).
        m.refreshMilliHz = (uint32_t)(((uint64_t)m.pixelClockKHz * 1000000ull + total / 2u) / total);
    }
    m.modeId = dpModeId(m.width, m.height, m.refreshMilliHz);
    return m;
}

bool sameMode(const DpDisplayMode &a, const DpDisplayMode &b) {
    return a.width == b.width && a.height == b.height &&
           a.refreshMilliHz == b.refreshMilliHz;
}

void addMode(DpModeList &out, const DpDisplayMode &m) {
    if (out.count >= kDpDisplayMaxModes) return;
    for (uint8_t i = 0; i < out.count; ++i)
        if (sameMode(out.modes[i], m)) {
            if (m.preferred) out.modes[i].preferred = true;
            return;
        }
    out.modes[out.count++] = m;
}

void finishPreferred(DpModeList &out) {
    uint8_t pi = 0;
    bool found = false;
    for (uint8_t i = 0; i < out.count; ++i) {
        if (out.modes[i].preferred) {
            if (!found) pi = i;
            else out.modes[i].preferred = false; // only one preferred entry
            found = true;
        }
    }
    if (!found && out.count > 0u) {
        out.modes[0].preferred = true;
        pi = 0;
    }
    out.preferredIndex = pi;
}

struct CtaVicEntry {
    uint8_t vic;
    uint16_t width, height;
    uint16_t hTotal, vTotal;
    uint16_t hFront, hSync, hBack;
    uint16_t vFront, vSync, vBack;
    uint32_t pixelClockKHz;
    uint32_t refreshMilliHz;
    bool hPositive, vPositive;
};

// CTA-861-G Table 1 progressive VICs (numeric timings from Linux
// drm_display_mode / CTA tables). We intentionally omit interlaced VICs.
constexpr CtaVicEntry kCtaVics[] = {
    {1, 640, 480, 800, 525, 16, 96, 48, 10, 2, 33, 25175, 59940, false, false},
    {2, 720, 480, 858, 525, 16, 62, 60, 9, 6, 30, 27000, 59940, false, false},
    {3, 720, 480, 858, 525, 16, 62, 60, 9, 6, 30, 27000, 59940, false, false},
    {4, 1280, 720, 1650, 750, 110, 40, 220, 5, 5, 20, 74250, 60000, true, true},
    {16, 1920, 1080, 2200, 1125, 88, 44, 148, 4, 5, 36, 148500, 60000, true, true},
    {17, 720, 576, 864, 625, 12, 64, 68, 5, 5, 39, 27000, 50000, false, false},
    {18, 720, 576, 864, 625, 12, 64, 68, 5, 5, 39, 27000, 50000, false, false},
    {19, 1280, 720, 1980, 750, 440, 40, 220, 5, 5, 20, 74250, 50000, true, true},
    {31, 1920, 1080, 2640, 1125, 528, 44, 148, 4, 5, 36, 148500, 50000, true, true},
    {32, 1920, 1080, 2750, 1125, 638, 44, 148, 4, 5, 36, 74250, 24000, true, true},
    {33, 1920, 1080, 2640, 1125, 528, 44, 148, 4, 5, 36, 74250, 25000, true, true},
    {34, 1920, 1080, 2200, 1125, 88, 44, 148, 4, 5, 36, 74250, 30000, true, true},
    {93, 3840, 2160, 5500, 2250, 1276, 88, 296, 8, 10, 72, 297000, 24000, true, true},
    {94, 3840, 2160, 5280, 2250, 1056, 88, 296, 8, 10, 72, 297000, 25000, true, true},
    {95, 3840, 2160, 4400, 2250, 176, 88, 296, 8, 10, 72, 297000, 30000, true, true},
    {96, 3840, 2160, 5280, 2250, 1056, 88, 296, 8, 10, 72, 594000, 50000, true, true},
    {97, 3840, 2160, 4400, 2250, 176, 88, 296, 8, 10, 72, 594000, 60000, true, true},
};

void appendCtaModes(const DpEdidReadResult &edid, DpModeList &out,
                    bool &havePreferred) {
    // Only parse real extension data: readEdid() sets extensionIncluded and
    // blocksRead when it fetched extensions; tests/builders may set either.
    if (!edid.info.extensionIncluded && edid.blocksRead < 2u) return;
    uint32_t blocks = edid.blocksRead;
    if (blocks < 2u) blocks = edid.info.blocksParsed;
    if (blocks > kEdidMaxBlocks) blocks = kEdidMaxBlocks;
    DpDisplayMode firstNative{}, firstAny{};
    bool hasNative = false, hasAny = false;
    for (uint32_t b = 1u; b < blocks; ++b) {
        const uint8_t *ext = edid.raw + b * kEdidBlockBytes;
        if (ext[0] != 0x02u) continue; // CTA-861, not DisplayID/other
        uint32_t dtdOff = ext[2];
        if (dtdOff < 4u || dtdOff > kEdidBlockBytes) dtdOff = 127u;
        uint32_t pos = 4u;
        while (pos < dtdOff) {
            const uint8_t hdr = ext[pos];
            const uint8_t tag = (uint8_t)(hdr >> 5);
            const uint8_t len = (uint8_t)(hdr & 0x1fu);
            if (pos + 1u + len > dtdOff) break;
            if (tag == 2u) { // Video Data Block: 7-bit SVD VIC + native bit7
                for (uint32_t i = 0; i < len; ++i) {
                    const uint8_t svd = ext[pos + 1u + i];
                    DpDisplayMode m{};
                    if (!dpCtaVicMode((uint8_t)(svd & 0x7fu), m)) continue;
                    addMode(out, m);
                    if (!hasAny) { firstAny = m; hasAny = true; }
                    if ((svd & 0x80u) != 0u && !hasNative) {
                        firstNative = m; hasNative = true;
                    }
                }
            }
            pos += 1u + len;
        }
    }
    if (!havePreferred && hasAny) {
        DpDisplayMode pick = hasNative ? firstNative : firstAny;
        for (uint8_t i = 0; i < out.count; ++i)
            if (sameMode(out.modes[i], pick)) {
                out.modes[i].preferred = true;
                havePreferred = true;
                break;
            }
    }
}

} // namespace

DpDisplayMode dpMode1080p60() {
    DpDisplayMode m{};
    m.width = 1920; m.height = 1080;
    m.hFrontPorch = 88; m.hSyncWidth = 44; m.hBackPorch = 148; m.hTotal = 2200;
    m.vFrontPorch = 4; m.vSyncWidth = 5; m.vBackPorch = 36; m.vTotal = 1125;
    m.pixelClockKHz = 148500;
    m.refreshMilliHz = 60000;
    m.hSyncPositive = true; m.vSyncPositive = true;
    m.modeId = dpModeId(m.width, m.height, m.refreshMilliHz);
    return m;
}

DpDisplayMode dpMode720p60() {
    DpDisplayMode m{};
    m.width = 1280; m.height = 720;
    m.hFrontPorch = 110; m.hSyncWidth = 40; m.hBackPorch = 220; m.hTotal = 1650;
    m.vFrontPorch = 5; m.vSyncWidth = 5; m.vBackPorch = 20; m.vTotal = 750;
    m.pixelClockKHz = 74250;
    m.refreshMilliHz = 60000;
    m.hSyncPositive = true; m.vSyncPositive = true;
    m.modeId = dpModeId(m.width, m.height, m.refreshMilliHz);
    return m;
}

DpDisplayMode dpMode1024x768p60() {
    DpDisplayMode m{};
    m.width = 1024; m.height = 768;
    m.hFrontPorch = 24; m.hSyncWidth = 136; m.hBackPorch = 160; m.hTotal = 1344;
    m.vFrontPorch = 3; m.vSyncWidth = 6; m.vBackPorch = 29; m.vTotal = 806;
    m.pixelClockKHz = 65000;
    m.refreshMilliHz = 60000;
    m.hSyncPositive = false; m.vSyncPositive = false;
    m.modeId = dpModeId(m.width, m.height, m.refreshMilliHz);
    return m;
}

bool dpCtaVicMode(uint8_t vic, DpDisplayMode &out) {
    out = DpDisplayMode{};
    for (const CtaVicEntry &e : kCtaVics) {
        if (e.vic != vic) continue;
        out.width = e.width;
        out.height = e.height;
        out.hFrontPorch = e.hFront;
        out.hSyncWidth = e.hSync;
        out.hBackPorch = e.hBack;
        out.hTotal = e.hTotal;
        out.vFrontPorch = e.vFront;
        out.vSyncWidth = e.vSync;
        out.vBackPorch = e.vBack;
        out.vTotal = e.vTotal;
        out.pixelClockKHz = e.pixelClockKHz;
        out.refreshMilliHz = e.refreshMilliHz;
        out.hSyncPositive = e.hPositive;
        out.vSyncPositive = e.vPositive;
        out.interlaced = false;
        out.modeId = dpModeId(out.width, out.height, out.refreshMilliHz);
        return true;
    }
    return false;
}

bool dpBuildModeList(const DpEdidReadResult &edid, bool allowFallback,
                     DpModeList &out) {
    out = DpModeList{};
    const uint8_t count = edid.info.modeCount;
    if (count > kEdidMaxModes) return false;
    DpDisplayMode preferred{};
    bool havePreferred = false;
    if (edid.info.hasPreferredMode) {
        preferred = fromVideoMode(edid.info.preferredMode, true);
        if (validModeFields(preferred)) havePreferred = true;
    }
    for (uint8_t i = 0; i < count; ++i) {
        DpDisplayMode m = fromVideoMode(edid.info.modes[i], false);
        if (!validModeFields(m)) continue;
        const bool isPref = havePreferred && (i == edid.info.preferredModeIndex);
        if (isPref) m.preferred = true;
        addMode(out, m);
    }
    if (havePreferred) {
        if (out.count >= kDpDisplayMaxModes) {
            // Preferred mode must always be selectable; replace the last entry
            // only if the EDID order put it beyond the fixed list bound.
            bool present = false;
            for (uint8_t i = 0; i < out.count; ++i)
                if (sameMode(out.modes[i], preferred)) present = true;
            if (!present) out.modes[out.count - 1u] = preferred;
        } else {
            addMode(out, preferred);
        }
    }
    // DTD-less CTA displays (many TVs) expose only SVD VICs; append those
    // after DTD/preferred modes so monitors with rich DTD tables keep their
    // order. Native SVD becomes preferred only when no DTD preferred exists.
    appendCtaModes(edid, out, havePreferred);
    if (out.count == 0u) {
        if (!allowFallback) return false;
        addMode(out, dpMode1080p60());
        addMode(out, dpMode720p60());
        out.usedFallback = true;
    }
    finishPreferred(out);
    return out.count > 0u;
}

bool dpModeFitsLink(const DpDisplayMode &mode, uint32_t linkRateKbps,
                    uint8_t lanes, uint8_t bitsPerPixel) {
    if (mode.pixelClockKHz == 0u || lanes == 0u || bitsPerPixel == 0u) return false;
    if (mode.hTotal == 0u || mode.vTotal == 0u) return false;
    // required = pixelClockKHz * 1000 * bpp
    // capacity = linkRateKbps * 1000 * lanes * 8/10
    const uint64_t required = (uint64_t)mode.pixelClockKHz * 1000ull * bitsPerPixel;
    const uint64_t capacity =
        (uint64_t)linkRateKbps * 1000ull * lanes * 8ull / 10ull;
    return required <= capacity;
}

uint8_t dpApplyDisplayLimits(DpModeList &list, const DpDisplayLimits &limits) {
    uint8_t kept = 0;
    uint8_t preferred = 0;
    bool havePreferred = false;
    for (uint8_t i = 0; i < list.count; ++i) {
        const DpDisplayMode &m = list.modes[i];
        bool ok = m.width <= limits.maxWidth && m.height <= limits.maxHeight;
        if (!limits.allowInterlaced && m.interlaced) ok = false;
        if (limits.linkRateKbps != 0u && limits.lanes != 0u &&
            !dpModeFitsLink(m, limits.linkRateKbps, limits.lanes,
                            limits.bitsPerPixel))
            ok = false;
        if (!ok) continue;
        if (m.preferred && !havePreferred) {
            preferred = kept;
            havePreferred = true;
        }
        if (kept != i) list.modes[kept] = m;
        ++kept;
    }
    list.count = kept;
    if (kept == 0u) {
        list.preferredIndex = 0;
        return 0;
    }
    for (uint8_t i = 0; i < kept; ++i) list.modes[i].preferred = false;
    if (!havePreferred) preferred = 0;
    list.modes[preferred].preferred = true;
    list.preferredIndex = preferred;
    return kept;
}

bool DpDisplayBroker::onEdid(const DpEdidReadResult &edid, bool allowFallback,
                             const DpDisplayLimits *limits) {
    const DpTopology oldTopology = status_.topology;
    const uint32_t topologyChanges = status_.topologyChanges;
    status_ = DpDisplayStatus{};
    status_.topology = oldTopology;
    status_.topologyChanges = topologyChanges;
    swapPending_ = false;
    pendingSeq_ = 0;
    DpModeList list;
    if (!dpBuildModeList(edid, allowFallback, list)) {
        status_.state = DpDisplayState::Failed;
        status_.lastError = DpDisplayError::BadMode;
        status_.published = false;
        if (callbacks_.onHotplug) callbacks_.onHotplug(callbacks_.ctx, false, 0, 0);
        return false;
    }
    if (limits != nullptr) {
        if (dpApplyDisplayLimits(list, *limits) == 0u) {
            if (!allowFallback) {
                status_.state = DpDisplayState::Failed;
                status_.lastError = DpDisplayError::BadMode;
                status_.published = false;
                if (callbacks_.onHotplug)
                    callbacks_.onHotplug(callbacks_.ctx, false, 0, 0);
                return false;
            }
            list = DpModeList{};
            addMode(list, dpMode1024x768p60());
            list.usedFallback = true;
            finishPreferred(list);
        }
    }
    modes_ = list;
    status_.state = DpDisplayState::Ready;
    status_.published = true;
    status_.modeCount = modes_.count;
    status_.preferredIndex = modes_.preferredIndex;
    status_.currentModeIndex = modes_.preferredIndex;
    status_.lastError = DpDisplayError::Ok;
    emitHotplug(true);
    if (callbacks_.onModeChanged) callbacks_.onModeChanged(callbacks_.ctx, modes_.modes[modes_.preferredIndex]);
    return true;
}

void DpDisplayBroker::cancelPendingSwap() {
    if (swapPending_) {
        const uint32_t seq = pendingSeq_;
        swapPending_ = false;
        pendingSeq_ = 0;
        status_.pendingSequence = 0;
        if (callbacks_.onSwapComplete) callbacks_.onSwapComplete(callbacks_.ctx, seq, false);
    }
}

void DpDisplayBroker::onDisconnect() {
    if (status_.state == DpDisplayState::Disconnected) return;
    cancelPendingSwap();
    if (status_.published || callbacks_.onHotplug)
        emitHotplug(false);
    status_.state = DpDisplayState::Disconnected;
    status_.published = false;
    status_.linkUp = false;
    status_.lastError = DpDisplayError::Ok;
}

bool DpDisplayBroker::selectMode(uint32_t index) {
    if (status_.state == DpDisplayState::Disconnected ||
        status_.state == DpDisplayState::Failed ||
        index >= modes_.count) {
        markError(DpDisplayError::BadMode);
        return false;
    }
    if (index == status_.currentModeIndex) {
        status_.lastError = DpDisplayError::Ok;
        return true;
    }
    status_.currentModeIndex = (uint8_t)index;
    status_.lastError = DpDisplayError::Ok;
    if (callbacks_.onModeChanged) callbacks_.onModeChanged(callbacks_.ctx, modes_.modes[index]);
    return true;
}

DpDisplayError DpDisplayBroker::startVideo() {
    if (status_.state == DpDisplayState::Disconnected ||
        status_.state == DpDisplayState::Failed) {
        markError(DpDisplayError::NotConnected);
        return DpDisplayError::NotConnected;
    }
    if (status_.state == DpDisplayState::Streaming) {
        markError(DpDisplayError::AlreadyStreaming);
        return DpDisplayError::AlreadyStreaming;
    }
    status_.state = DpDisplayState::Streaming;
    status_.linkUp = true;
    status_.lastError = DpDisplayError::Ok;
    if (!status_.published) emitHotplug(true);
    return DpDisplayError::Ok;
}

void DpDisplayBroker::stopVideo() {
    if (status_.state == DpDisplayState::Streaming) {
        status_.state = DpDisplayState::Ready;
        status_.linkUp = false;
    }
}

bool DpDisplayBroker::submitSwap(const DpSwapRequest &request) {
    if (status_.state != DpDisplayState::Streaming) {
        ++status_.swapsRejected;
        markError(DpDisplayError::NotStreaming);
        return false;
    }
    if (swapPending_) {
        ++status_.swapsBusy;
        markError(DpDisplayError::SwapBusy);
        return false;
    }
    if (modes_.count == 0u || status_.currentModeIndex >= modes_.count) {
        ++status_.swapsRejected;
        markError(DpDisplayError::BadMode);
        return false;
    }
    if (request.sequence == 0u ||
        request.sequence <= status_.lastCompletedSequence) {
        ++status_.swapsRejected;
        markError(DpDisplayError::SwapRejectedSequence);
        return false;
    }
    if (request.format != kDpPixelFormatBgra8888) {
        ++status_.swapsRejected;
        markError(DpDisplayError::SwapRejectedFormat);
        return false;
    }
    const DpDisplayMode &m = modes_.modes[status_.currentModeIndex];
    if (request.width != m.width || request.height != m.height ||
        request.strideBytes < (uint32_t)m.width * 4u ||
        (request.strideBytes & 3u) != 0u) {
        ++status_.swapsRejected;
        markError(DpDisplayError::SwapRejectedGeometry);
        return false;
    }
    swapPending_ = true;
    pendingSeq_ = request.sequence;
    ++status_.swapsAccepted;
    status_.pendingSequence = request.sequence;
    status_.lastError = DpDisplayError::Ok;
    return true;
}

void DpDisplayBroker::onVsync(uint64_t timestampNs) {
    if (status_.state != DpDisplayState::Streaming) return;
    ++status_.vsyncCount;
    if (swapPending_) {
        const uint32_t seq = pendingSeq_;
        swapPending_ = false;
        pendingSeq_ = 0;
        status_.pendingSequence = 0;
        status_.lastCompletedSequence = seq;
        ++status_.swapsCompleted;
        if (callbacks_.onSwapComplete) callbacks_.onSwapComplete(callbacks_.ctx, seq, true);
    }
    if (callbacks_.onVsync) callbacks_.onVsync(callbacks_.ctx, timestampNs);
}

bool DpDisplayBroker::setTopology(DpTopology topology) {
    if (status_.state == DpDisplayState::Disconnected ||
        status_.state == DpDisplayState::Failed) {
        markError(DpDisplayError::NotConnected);
        return false;
    }
    if (status_.topology == topology) return true;
    status_.topology = topology;
    ++status_.topologyChanges;
    status_.lastError = DpDisplayError::Ok;
    if (callbacks_.onTopologyChanged) callbacks_.onTopologyChanged(callbacks_.ctx, topology);
    return true;
}

bool DpDisplayBroker::currentMode(DpDisplayMode &out) const {
    if (modes_.count == 0u || status_.currentModeIndex >= modes_.count) return false;
    out = modes_.modes[status_.currentModeIndex];
    return true;
}

void DpDisplayBroker::emitHotplug(bool connected) {
    status_.published = connected;
    if (callbacks_.onHotplug)
        callbacks_.onHotplug(callbacks_.ctx, connected,
                             connected ? (uint32_t)modes_.count : 0u,
                             connected ? modes_.preferredIndex : 0u);
}

} // namespace GaokunDp
