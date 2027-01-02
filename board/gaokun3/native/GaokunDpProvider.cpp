// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpProvider.cpp: timing payload builder, UUID and registration model.

#include "GaokunDpProvider.h"

namespace GaokunDp {
namespace {

void putLe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}
void putLe64(uint8_t *p, uint64_t v) {
    for (uint32_t i = 0; i < 8u; ++i)
        p[i] = (uint8_t)((v >> (8u * i)) & 0xffu);
}

uint32_t fnv1a(const uint8_t *data, size_t len, uint32_t seed = 2166136261u) {
    uint32_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 16777619u;
    }
    return h;
}

void hexByte(uint8_t v, char *out) {
    static const char kHex[] = "0123456789ABCDEF";
    out[0] = kHex[(v >> 4) & 0x0fu];
    out[1] = kHex[v & 0x0fu];
}

} // namespace

bool dpBuildTimingPayload(const DpDisplayMode &mode, DpTimingPayload &out) {
    out = DpTimingPayload{};
    if (mode.width == 0u || mode.height == 0u || mode.hTotal == 0u ||
        mode.vTotal == 0u || mode.pixelClockKHz == 0u)
        return false;
    if (mode.hTotal < mode.width || mode.vTotal < mode.height) return false;
    uint8_t *b = out.bytes;
    // IOAVVideoTimingData element layout from sheng SGD:683-706, verified by
    // the 1080p60 fixture in Appendix B:
    //   +4 hTotal, +8 hActive, +12 hSyncWidth, +16 hBackPorch, +20 hFrontPorch,
    //   +28 hSyncPolarity, +36 vTotal, +40 vActive, +44 vSyncWidth,
    //   +48 vBackPorch, +52 vFrontPorch, +56 refresh(16.16), +68 pclk Hz(u64).
    putLe32(b + 4, mode.hTotal);
    putLe32(b + 8, mode.width);
    putLe32(b + 12, mode.hSyncWidth);
    putLe32(b + 16, mode.hBackPorch);
    putLe32(b + 20, mode.hFrontPorch);
    putLe32(b + 28, mode.hSyncPositive ? 1u : 0u);
    putLe32(b + 36, mode.vTotal);
    putLe32(b + 40, mode.height);
    putLe32(b + 44, mode.vSyncWidth);
    putLe32(b + 48, mode.vBackPorch);
    putLe32(b + 52, mode.vFrontPorch);
    uint32_t hz = (mode.refreshMilliHz + 500u) / 1000u;
    if (hz == 0u) hz = 60u;
    putLe32(b + 56, hz << 16);
    putLe64(b + 68, (uint64_t)mode.pixelClockKHz * 1000ull);
    return true;
}

uint32_t dpTimingIdForIndex(uint8_t index) { return kExtTimingBase + index; }
uint32_t dpTimingScore(uint8_t index, uint8_t activeIndex) {
    return (index == activeIndex) ? kExtActiveScore
                                  : (kExtBaseScore - (uint32_t)index);
}

bool dpBuildTimingElement(const DpDisplayMode &mode, uint8_t index,
                          uint8_t activeIndex, DpTimingElement &out) {
    out = DpTimingElement{};
    if (index >= kDpDisplayMaxModes) return false;
    out.timingId = dpTimingIdForIndex(index);
    out.colorId = kExtColorId;
    out.score = dpTimingScore(index, activeIndex);
    return dpBuildTimingPayload(mode, out.payload);
}

bool dpFormatDisplayUuid(char out[37], const char *pnp, uint16_t productCode,
                         uint32_t serialNumber, const char *domain) {
    if (out == nullptr) return false;
    uint8_t tag[64] = {};
    size_t n = 0;
    if (domain != nullptr) {
        while (domain[n] != '\0' && n < 24u) {
            tag[n] = (uint8_t)domain[n];
            ++n;
        }
    }
    if (pnp != nullptr) {
        for (size_t i = 0; i < 3u && pnp[i] != '\0'; ++i) tag[n++] = (uint8_t)pnp[i];
    }
    tag[n++] = (uint8_t)(productCode & 0xffu);
    tag[n++] = (uint8_t)(productCode >> 8);
    for (uint32_t i = 0; i < 4u; ++i) tag[n++] = (uint8_t)((serialNumber >> (8u * i)) & 0xffu);
    uint32_t h1 = fnv1a(tag, n);
    uint32_t h2 = fnv1a(tag, n, 0x811c9dc5u ^ 0x9e3779b9u);
    uint32_t h3 = fnv1a(tag, n, h1 ^ 0x5bd1e995u);
    uint32_t h4 = fnv1a(tag, n, h2 + 0x27d4eb2fu);
    // Set RFC-4122 version 4 / variant bits so the string is a valid UUID
    // shape; the value is deterministic for a given sink identity.
    h2 = (h2 & 0xffff0fffu) | 0x00004000u;
    h3 = (h3 & 0x3fffffffu) | 0x80000000u;
    const uint8_t v[16] = {
        (uint8_t)(h1 >> 24), (uint8_t)(h1 >> 16), (uint8_t)(h1 >> 8), (uint8_t)h1,
        (uint8_t)(h2 >> 24), (uint8_t)(h2 >> 16), (uint8_t)(h2 >> 8), (uint8_t)h2,
        (uint8_t)(h3 >> 24), (uint8_t)(h3 >> 16), (uint8_t)(h3 >> 8), (uint8_t)h3,
        (uint8_t)(h4 >> 24), (uint8_t)(h4 >> 16), (uint8_t)(h4 >> 8), (uint8_t)h4,
    };
    // Group sizes in bytes (each byte becomes two hex characters):
    // 4-2-2-2-6 bytes -> 8-4-4-4-12 UUID characters.
    static constexpr uint32_t kDash[5] = {4, 2, 2, 2, 6};
    size_t o = 0;
    size_t vi = 0;
    for (uint32_t g = 0; g < 5u; ++g) {
        if (g != 0u) out[o++] = '-';
        for (uint32_t j = 0; j < kDash[g]; ++j) {
            hexByte(v[vi++], out + o);
            o += 2u;
        }
    }
    out[o] = '\0';
    return true;
}

void DpExtRegistration::disable() {
    enabled_ = false;
    modesReady_ = false;
    published_ = false;
    hotplug_ = false;
    ++generation_;
}

DpExtRegError DpExtRegistration::publish() {
    if (!enabled_) return DpExtRegError::Disabled;
    if (published_) return DpExtRegError::AlreadyPublished;
    if (!modesReady_) return DpExtRegError::ModesNotReady;
    published_ = true;
    hotplug_ = false;
    ++generation_;
    return DpExtRegError::Ok;
}

DpExtRegError DpExtRegistration::startHotplug(uint32_t generation) {
    if (!enabled_) return DpExtRegError::Disabled;
    if (generation != generation_) return DpExtRegError::StaleGeneration;
    if (!published_) return DpExtRegError::NotPublished;
    hotplug_ = true;
    return DpExtRegError::Ok;
}

DpExtRegError DpExtRegistration::stopHotplug(uint32_t generation) {
    if (!enabled_) return DpExtRegError::Disabled;
    if (generation != generation_) return DpExtRegError::StaleGeneration;
    if (!published_) return DpExtRegError::NotPublished;
    hotplug_ = false;
    return DpExtRegError::Ok;
}

DpExtRegError DpExtRegistration::unpublish() {
    if (!published_) return DpExtRegError::NotPublished;
    published_ = false;
    hotplug_ = false;
    modesReady_ = false;
    ++generation_;
    return DpExtRegError::Ok;
}

DpExtProvider::DpExtProvider(const DpExtProviderCallbacks &cb,
                             const DpDisplayLimits &limits)
    : cb_(cb), limits_(limits) {
    DpDisplayCallbacks bc{};
    bc.ctx = this;
    bc.onHotplug = &DpExtProvider::thunkHotplug;
    bc.onModeChanged = &DpExtProvider::thunkMode;
    bc.onSwapComplete = &DpExtProvider::thunkSwap;
    bc.onVsync = &DpExtProvider::thunkVsync;
    bc.onTopologyChanged = &DpExtProvider::thunkTopology;
    broker_.setCallbacks(bc);
}

void DpExtProvider::enable() {
    reg_.enable();
    if (broker_.modes().count > 0u) reg_.noteModesReady();
}

bool DpExtProvider::onEdid(const DpEdidReadResult &edid, bool allowFallback) {
    if (active_ || reg_.hotplug()) return false;
    propertiesReady_ = false;
    if (!broker_.onEdid(edid, allowFallback, &limits_)) return false;
    identity_ = edid.info;
    elementCount_ = broker_.modes().count;
    const uint8_t activeIdx = broker_.status().currentModeIndex;
    for (uint8_t i = 0; i < elementCount_; ++i) {
        DpTimingElement e;
        if (!dpBuildTimingElement(broker_.modes().modes[i], i, activeIdx, e))
            return false;
        elements_[i] = e;
    }
    const char *pnp = identity_.manufacturer;
    const char *domain = "gaokun3-ext-dp";
    if (!dpFormatDisplayUuid(uuid_, pnp, identity_.productCode,
                             identity_.serialNumber, domain))
        uuid_[0] = '\0';
    if (cb_.publishProperties &&
        !cb_.publishProperties(cb_.ctx, broker_.modes(), elements_, elementCount_,
                               uuid_, &edid)) return false;
    propertiesReady_ = true;
    reg_.noteModesReady();
    return true;
}

DpExtRegError DpExtProvider::startVideo() {
    if (active_) return DpExtRegError::Ok;
    if (!propertiesReady_ || broker_.modes().count == 0u) return DpExtRegError::ModesNotReady;
    const DpDisplayError be = broker_.startVideo();
    if (be != DpDisplayError::Ok) {
        if (be == DpDisplayError::AlreadyStreaming) {
            // Already active; make sure publication/hotplug reflect it.
        } else {
            return DpExtRegError::ModesNotReady;
        }
    }
    if (!reg_.enabled()) reg_.enable();
    if (!reg_.published()) {
        reg_.noteModesReady();
        const DpExtRegError pub = reg_.publish();
        if (pub != DpExtRegError::Ok) return pub;
        if (cb_.publishNodeAndService && !cb_.publishNodeAndService(cb_.ctx, true)) {
            (void)reg_.unpublish();
            broker_.onDisconnect();
            propertiesReady_ = false;
            return DpExtRegError::PublishFailed;
        }
    }
    active_ = true;
    const DpExtRegError hp = reg_.startHotplug(reg_.generation());
    if (hp != DpExtRegError::Ok) return hp;
    if (cb_.hotplugNotify) cb_.hotplugNotify(cb_.ctx, true);
    DpDisplayMode cur;
    if (broker_.currentMode(cur) && cb_.modeChanged)
        cb_.modeChanged(cb_.ctx, cur, timingIdForCurrent());
    return DpExtRegError::Ok;
}

void DpExtProvider::onDisconnect() {
    beginDisconnect();
    finishDisconnect();
}

void DpExtProvider::beginDisconnect() {
    active_ = false;
    propertiesReady_ = false;
    broker_.onDisconnect();
}

void DpExtProvider::finishDisconnect() {
    if (reg_.published() && reg_.hotplug()) {
        (void)reg_.stopHotplug(reg_.generation());
        if (cb_.hotplugNotify) cb_.hotplugNotify(cb_.ctx, false);
    }
    // Node/service stay registered for fast replug and count stability.
}

bool DpExtProvider::selectMode(uint32_t index) {
    if (!propertiesReady_ || broker_.status().pendingSequence || index >= broker_.modes().count) return false;
    const DpDisplayMode &m = broker_.modes().modes[index];
    if (cb_.applyMode && !cb_.applyMode(cb_.ctx, m, index)) return false;
    if (!broker_.selectMode(index)) return false;
    for (uint8_t i = 0; i < elementCount_; ++i)
        elements_[i].score = dpTimingScore(i, (uint8_t)index);
    return true;
}

bool DpExtProvider::submitSwap(const DpSwapRequest &request) {
    return active_ && broker_.submitSwap(request);
}

void DpExtProvider::onVsync(uint64_t timestampNs) {
    broker_.onVsync(timestampNs);
}

bool DpExtProvider::setTopology(DpTopology topology) {
    return broker_.setTopology(topology);
}

void DpExtProvider::shutdown() {
    onDisconnect();
    if (reg_.published()) {
        if (cb_.publishNodeAndService && !cb_.publishNodeAndService(cb_.ctx, false)) return;
        (void)reg_.unpublish();
    }
    reg_.disable();
    active_ = false;
}

void DpExtProvider::thunkMode(void *ctx, const DpDisplayMode &m) {
    auto *p = static_cast<DpExtProvider *>(ctx);
    if (!p->active_) return;
    if (p->cb_.modeChanged)
        p->cb_.modeChanged(p->cb_.ctx, m, p->timingIdForCurrent());
}
void DpExtProvider::thunkSwap(void *ctx, uint32_t seq, bool ok) {
    auto *p = static_cast<DpExtProvider *>(ctx);
    if (p->cb_.swapComplete) p->cb_.swapComplete(p->cb_.ctx, seq, ok);
}
void DpExtProvider::thunkVsync(void *ctx, uint64_t ns) {
    auto *p = static_cast<DpExtProvider *>(ctx);
    if (p->cb_.vsync) p->cb_.vsync(p->cb_.ctx, ns);
}
void DpExtProvider::thunkTopology(void *ctx, DpTopology t) {
    auto *p = static_cast<DpExtProvider *>(ctx);
    if (p->cb_.topologyChanged) p->cb_.topologyChanged(p->cb_.ctx, t);
}

} // namespace GaokunDp
