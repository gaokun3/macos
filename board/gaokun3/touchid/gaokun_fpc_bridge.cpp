// SPDX-License-Identifier: LGPL-2.1-or-later
// Gaokun3 GDIX5125 bridge implementing NativeTouchID's sheng_fpc_bridge.h ABI
// over GaokunFingerprintUserClient (abi=3) + gaokun3-matcher + GkStore.
#include "sheng_fpc_bridge.h"
#include "GaokunFpAbi.h"
#include "gaokun_store.h"
#include "gaokun_templates.h"

#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

namespace {

#define GK_LOG(fmt, ...) do { fprintf(stderr, "[gaokun-bridge] " fmt "\n", ##__VA_ARGS__); fflush(stderr); } while (0)

constexpr uint32_t kDaemonStoreUid = 10001u;
constexpr const char *kLockPath = "/var/run/gaokun-fp-operation.lock";

enum class SensorPhase {
    Closed,
    Ready,
    ArmedDown,
    FingerDown,
    ArmedUp,
};

struct GkBridgeState {
    pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    io_connect_t port = IO_OBJECT_NULL;
    SensorPhase phase = SensorPhase::Closed;
    gkfp::Frame base{};
    gkfp::Frame raw{};
    Gaokun3Frame lastFrame{};
    bool hasBase = false;
    bool hasLastFrame = false;

    GkStore store;
    bool storeReady = false;
    GkTemplate slots[GK_SLOTS]{};

    unsigned enrollSlot = 0;
    GkTemplate enrollTpl{};
};

GkBridgeState gState;

uint64_t nowMs() {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000ull;
}

bool ioCall(gkfp::Method op, gkfp::Frame *outFrame = nullptr, uint64_t *outEvent = nullptr,
            const void *inStruct = nullptr, size_t inStructSize = 0) {
    if (gState.port == IO_OBJECT_NULL) return false;
    uint32_t outCount = outEvent ? 1u : 0u;
    size_t outSize = outFrame ? sizeof(*outFrame) : 0u;
    kern_return_t rc = IOConnectCallMethod(
        gState.port, static_cast<uint32_t>(op),
        nullptr, 0,
        inStruct, inStructSize,
        outEvent, &outCount,
        outFrame, &outSize);
    if (rc != kIOReturnSuccess) return false;
    if (outEvent && outCount != 1u) return false;
    if (outFrame && outSize != sizeof(*outFrame)) return false;
    return true;
}

bool ensurePortLocked() {
    if (gState.port != IO_OBJECT_NULL) return true;
    io_service_t svc = IOServiceGetMatchingService(
        kIOMainPortDefault, IOServiceMatching("GaokunFingerprint"));
    if (!svc) return false;
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t rc = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (rc != kIOReturnSuccess || conn == IO_OBJECT_NULL) return false;
    gState.port = conn;
    gState.phase = SensorPhase::Closed;
    return true;
}

bool ensureStoreLocked() {
    if (!gState.storeReady) {
        if (!gState.store.start(kDaemonStoreUid, true)) return false;
        gState.storeReady = true;
    }
    return gState.store.load(gState.slots);
}

void closePortLocked() {
    if (gState.port != IO_OBJECT_NULL) {
        IOServiceClose(gState.port);
        gState.port = IO_OBJECT_NULL;
    }
    gState.phase = SensorPhase::Closed;
}

bool ensureSensorReadyLocked() {
    if (!ensurePortLocked()) return false;
    if (gState.phase == SensorPhase::Closed) {
        if (!ioCall(gkfp::Init)) {
            GK_LOG("Init failed on existing port, reopening IOUserClient");
            closePortLocked();
            if (!ensurePortLocked() || !ioCall(gkfp::Init)) {
                closePortLocked();
                return false;
            }
        }
        gState.phase = SensorPhase::Ready;
        if (!gState.hasBase) {
            if (!ioCall(gkfp::Baseline, &gState.base)) {
                closePortLocked();
                return false;
            }
            gState.hasBase = true;
        }
    }
    return true;
}

void cancelToReadyLocked() {
    if (gState.port == IO_OBJECT_NULL) return;
    if (gState.phase == SensorPhase::ArmedDown ||
        gState.phase == SensorPhase::FingerDown ||
        gState.phase == SensorPhase::ArmedUp) {
        if (ioCall(gkfp::Cancel)) {
            gState.phase = SensorPhase::Ready;
        } else {
            GK_LOG("Cancel failed, closing port for clean reopen");
            closePortLocked();
        }
    }
}

bool ensureArmedDownLocked() {
    if (!ensureSensorReadyLocked()) return false;
    if (gState.phase == SensorPhase::ArmedDown) return true;
    if (gState.phase != SensorPhase::Ready) {
        cancelToReadyLocked();
        if (!ensureSensorReadyLocked()) return false;
    }
    if (!ioCall(gkfp::ArmDown)) {
        GK_LOG("ArmDown failed, reopening port and retrying");
        closePortLocked();
        if (!ensureSensorReadyLocked() || !ioCall(gkfp::ArmDown)) {
            closePortLocked();
            return false;
        }
    }
    gState.phase = SensorPhase::ArmedDown;
    return true;
}

int captureAndDecodeLocked(int32_t *ta_status) {
    gk_erase(&gState.raw, sizeof(gState.raw));
    gk_erase(&gState.lastFrame, sizeof(gState.lastFrame));
    gState.hasLastFrame = false;

    usleep(80000); /* let finger settle on sensor before capture */
    if (!ioCall(gkfp::Capture, &gState.raw)) {
        cancelToReadyLocked();
        if (ta_status) *ta_status = -1;
        return -1;
    }
    bool valid = gk_decode(gState.raw.sample, gState.base.sample, &gState.lastFrame);
    gk_erase(&gState.raw, sizeof(gState.raw));

    if (ioCall(gkfp::ArmUp)) {
        gState.phase = SensorPhase::ArmedUp;
    } else {
        gState.phase = SensorPhase::Ready;
    }

    if (!valid) {
        if (ta_status) *ta_status = 2;
        return 2;
    }
    gState.hasLastFrame = true;
    if (ta_status) *ta_status = 0;
    return 0;
}

} // namespace

extern "C" {

int sheng_fpc_open(sheng_fpc_client *c, const char *db_path) {
    if (!c) return -1;
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->lock_fd = -1;
    if (db_path) snprintf(c->db_path, sizeof(c->db_path), "%s", db_path);

    pthread_mutex_lock(&gState.mu);
    bool ok = ensurePortLocked();
    pthread_mutex_unlock(&gState.mu);
    if (!ok) return -1;
    c->fd = 1;
    return 0;
}

void sheng_fpc_close(sheng_fpc_client *c) {
    if (!c) return;
    sheng_fpc_unlock(c);
    c->fd = -1;
    c->ready = 0;
}

int sheng_fpc_lock(sheng_fpc_client *c) {
    if (!c) return -1;
    if (c->lock_fd >= 0) return 0;
    int fd = open(kLockPath, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return -1;
    }
    c->lock_fd = fd;
    return 0;
}

void sheng_fpc_unlock(sheng_fpc_client *c) {
    if (!c || c->lock_fd < 0) return;
    flock(c->lock_fd, LOCK_UN);
    close(c->lock_fd);
    c->lock_fd = -1;
}

int sheng_fpc_prepare_sensor(sheng_fpc_client *c) {
    if (!c) return -1;
    pthread_mutex_lock(&gState.mu);
    bool ok = ensureSensorReadyLocked();
    pthread_mutex_unlock(&gState.mu);
    return ok ? 0 : -1;
}

int sheng_fpc_ensure_ready(sheng_fpc_client *c) {
    if (!c) return -1;
    pthread_mutex_lock(&gState.mu);
    bool ok = ensureStoreLocked() && ensureSensorReadyLocked();
    pthread_mutex_unlock(&gState.mu);
    if (!ok) return -1;
    c->ready = 1;
    return 0;
}

int sheng_fpc_cancel(sheng_fpc_client *c) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    cancelToReadyLocked();
    pthread_mutex_unlock(&gState.mu);
    return 0;
}

int sheng_fpc_prepare_enroll(sheng_fpc_client *c, int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    if (!ensureStoreLocked() || !ensureSensorReadyLocked()) {
        pthread_mutex_unlock(&gState.mu);
        if (ta_status) *ta_status = -1;
        return -1;
    }
    unsigned freeSlot = 0;
    for (unsigned i = 0; i < GK_SLOTS; ++i) {
        if (gState.slots[i].count == 0) {
            freeSlot = i + 1;
            break;
        }
    }
    if (!freeSlot) {
        pthread_mutex_unlock(&gState.mu);
        if (ta_status) *ta_status = -2;
        return -1;
    }
    cancelToReadyLocked();
    gState.enrollSlot = freeSlot;
    gk_erase(&gState.enrollTpl, sizeof(gState.enrollTpl));
    GK_LOG("prepare_enroll slot=%u", freeSlot);
    pthread_mutex_unlock(&gState.mu);
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_enroll_step(sheng_fpc_client *c, uint32_t *remaining, int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    if (!gState.enrollSlot || !gState.hasLastFrame) {
        pthread_mutex_unlock(&gState.mu);
        if (ta_status) *ta_status = -1;
        return -1;
    }
    bool accepted = gk_append(&gState.enrollTpl, &gState.lastFrame);
    gState.hasLastFrame = false;
    uint32_t count = gState.enrollTpl.count;
    uint32_t rem = 0;
    if (count < GK_STEPS) {
        rem = ((GK_STEPS - count) * SHENG_FPC_ENROLL_STEPS) / GK_STEPS;
        if (rem == 0) rem = 1;
    }
    pthread_mutex_unlock(&gState.mu);

    GK_LOG("enroll_step accepted=%d count=%u/%u rem=%u", accepted ? 1 : 0, count, (unsigned)GK_STEPS, rem);
    if (remaining) *remaining = rem;
    if (ta_status) *ta_status = accepted ? 0 : 1;
    return 0;
}

int sheng_fpc_end_enroll(sheng_fpc_client *c, uint32_t *fid, int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    if (!gState.enrollSlot || gState.enrollTpl.count < GK_STEPS) {
        pthread_mutex_unlock(&gState.mu);
        if (fid) *fid = 0;
        if (ta_status) *ta_status = -1;
        return -1;
    }
    unsigned slot = gState.enrollSlot;
    bool ok = gState.store.add(slot, gState.enrollTpl) && gState.store.load(gState.slots);
    gk_erase(&gState.enrollTpl, sizeof(gState.enrollTpl));
    gState.enrollSlot = 0;
    cancelToReadyLocked();
    GK_LOG("end_enroll slot=%u ok=%d", slot, ok ? 1 : 0);
    pthread_mutex_unlock(&gState.mu);

    if (!ok) {
        if (fid) *fid = 0;
        if (ta_status) *ta_status = -1;
        return -1;
    }
    if (fid) *fid = slot;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_wait_finger_ex(sheng_fpc_client *c, unsigned timeout_ms, unsigned poll_ms,
                             sheng_fpc_cancel_cb cancelled, void *cancel_ctx,
                             int32_t *ta_status) {
    (void)c;
    if (poll_ms < 10u) poll_ms = 25u;
    uint64_t deadline = nowMs() + timeout_ms;

    pthread_mutex_lock(&gState.mu);
    if (!ensureArmedDownLocked()) {
        pthread_mutex_unlock(&gState.mu);
        if (ta_status) *ta_status = -1;
        return -1;
    }
    pthread_mutex_unlock(&gState.mu);

    for (;;) {
        if (cancelled && cancelled(cancel_ctx)) {
            pthread_mutex_lock(&gState.mu);
            cancelToReadyLocked();
            pthread_mutex_unlock(&gState.mu);
            if (ta_status) *ta_status = 0;
            return 1;
        }
        uint64_t ev = 0;
        pthread_mutex_lock(&gState.mu);
        bool ok = ioCall(gkfp::Poll, nullptr, &ev);
        if (ok && ev == 1u) {
            gState.phase = SensorPhase::FingerDown;
            pthread_mutex_unlock(&gState.mu);
            if (ta_status) *ta_status = 0;
            return 0;
        }
        if (!ok) {
            cancelToReadyLocked();
            pthread_mutex_unlock(&gState.mu);
            if (ta_status) *ta_status = -1;
            return -1;
        }
        pthread_mutex_unlock(&gState.mu);

        if (nowMs() >= deadline) {
            if (ta_status) *ta_status = 0;
            return 1;
        }
        usleep(poll_ms * 1000u);
    }
}

int sheng_fpc_capture_image(sheng_fpc_client *c, int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    int rc = captureAndDecodeLocked(ta_status);
    pthread_mutex_unlock(&gState.mu);
    return rc;
}

int sheng_fpc_wait_touch_ex(sheng_fpc_client *c, unsigned timeout_ms, unsigned poll_ms,
                            sheng_fpc_cancel_cb cancelled, void *cancel_ctx,
                            int32_t *ta_status) {
    int frc = sheng_fpc_wait_finger_ex(c, timeout_ms, poll_ms, cancelled, cancel_ctx, ta_status);
    if (frc != 0) return frc;
    return sheng_fpc_capture_image(c, ta_status);
}

int sheng_fpc_wait_touch(sheng_fpc_client *c, unsigned timeout_ms, int32_t *ta_status) {
    return sheng_fpc_wait_touch_ex(c, timeout_ms, 25u, nullptr, nullptr, ta_status);
}

int sheng_fpc_check_lost(sheng_fpc_client *c, int *lost, int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    if (gState.phase != SensorPhase::ArmedUp) {
        pthread_mutex_unlock(&gState.mu);
        if (lost) *lost = 1;
        if (ta_status) *ta_status = 0;
        return 0;
    }
    uint64_t ev = 0;
    bool ok = ioCall(gkfp::Poll, nullptr, &ev);
    if (!ok) {
        cancelToReadyLocked();
        pthread_mutex_unlock(&gState.mu);
        if (lost) *lost = 1;
        if (ta_status) *ta_status = -1;
        return -1;
    }
    bool isUp = (ev == 2u);
    if (isUp) gState.phase = SensorPhase::Ready;
    pthread_mutex_unlock(&gState.mu);
    if (lost) *lost = isUp ? 1 : 0;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_wait_release(sheng_fpc_client *c, unsigned max_ms) {
    uint64_t deadline = nowMs() + max_ms;
    for (;;) {
        int lost = 0;
        if (sheng_fpc_check_lost(c, &lost, nullptr) != 0) return -1;
        if (lost) return 0;
        if (nowMs() >= deadline) {
            sheng_fpc_cancel(c);
            return 0;
        }
        usleep(25000);
    }
}

int sheng_fpc_begin_identify(sheng_fpc_client *c, uint32_t *enrolled_count, int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    if (!ensureStoreLocked() || !ensureSensorReadyLocked()) {
        pthread_mutex_unlock(&gState.mu);
        if (enrolled_count) *enrolled_count = 0;
        if (ta_status) *ta_status = -1;
        return -1;
    }
    cancelToReadyLocked();
    uint32_t n = 0;
    for (unsigned i = 0; i < GK_SLOTS; ++i) {
        if (gState.slots[i].count > 0) n++;
    }
    GK_LOG("begin_identify enrolled=%u", n);
    pthread_mutex_unlock(&gState.mu);
    if (enrolled_count) *enrolled_count = n;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_identify(sheng_fpc_client *c, uint32_t *matched_fid, uint32_t *matched,
                       int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    if (!gState.hasLastFrame) {
        pthread_mutex_unlock(&gState.mu);
        if (matched_fid) *matched_fid = 0;
        if (matched) *matched = 0;
        if (ta_status) *ta_status = -1;
        return -1;
    }
    unsigned found = gk_identify(gState.slots, &gState.lastFrame);
    gState.hasLastFrame = false;
    GK_LOG("identify found=%u", found);
    pthread_mutex_unlock(&gState.mu);

    if (matched_fid) *matched_fid = found;
    if (matched) *matched = found ? 1u : 0u;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_identify_update(sheng_fpc_client *c, int *updated) {
    (void)c;
    if (updated) *updated = 0;
    return 0;
}

int sheng_fpc_arm_bio_unlock(sheng_fpc_client *c) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    bool ok = ensurePortLocked() && ioCall(gkfp::ArmBioUnlock);
    GK_LOG("arm_bio_unlock ok=%d", ok ? 1 : 0);
    pthread_mutex_unlock(&gState.mu);
    return ok ? 0 : -1;
}

int sheng_fpc_add_acm_match(sheng_fpc_client *c, const sheng_fpc_acm_match *match) {
    (void)c;
    if (!match || match->acm_context_len == 0 || match->acm_context_len > gkfp::acmMaxCtx)
        return -1;
    gkfp::AcmMatch req{};
    req.user_id = match->user_id;
    memcpy(req.identity_uuid, match->identity_uuid, 16);
    memcpy(req.catacomb_uuid, match->catacomb_uuid, 16);
    memcpy(req.db_hash, match->db_hash, 32);
    memcpy(req.keybag_uuid, match->keybag_uuid, 16);
    req.acm_context_len = match->acm_context_len;
    req.acm_scope = 1u;
    memcpy(req.acm_context, match->acm_context, match->acm_context_len);

    pthread_mutex_lock(&gState.mu);
    bool ok = ensurePortLocked() && ioCall(gkfp::AddAcmMatch, nullptr, nullptr, &req, sizeof(req));
    GK_LOG("add_acm_match uid=%u len=%u ok=%d", req.user_id, req.acm_context_len, ok ? 1 : 0);
    pthread_mutex_unlock(&gState.mu);
    return ok ? 0 : -1;
}

int sheng_fpc_list(sheng_fpc_client *c, sheng_fpc_fid *out, uint32_t max, uint32_t *count,
                   int32_t *ta_status) {
    (void)c;
    pthread_mutex_lock(&gState.mu);
    if (!ensureStoreLocked()) {
        pthread_mutex_unlock(&gState.mu);
        if (count) *count = 0;
        if (ta_status) *ta_status = -1;
        return -1;
    }
    uint32_t n = 0;
    for (unsigned i = 0; i < GK_SLOTS && n < max; ++i) {
        if (gState.slots[i].count > 0) {
            if (out) {
                out[n].fid = i + 1;
                out[n].ta_status = 0;
            }
            n++;
        }
    }
    pthread_mutex_unlock(&gState.mu);
    if (count) *count = n;
    if (ta_status) *ta_status = 0;
    return 0;
}

int sheng_fpc_delete(sheng_fpc_client *c, uint32_t fid, int32_t *ta_status) {
    (void)c;
    if (fid < 1 || fid > GK_SLOTS) {
        if (ta_status) *ta_status = -1;
        return -1;
    }
    pthread_mutex_lock(&gState.mu);
    bool ok = ensureStoreLocked() && (gState.store.remove(fid) || errno == ENOENT) && gState.store.load(gState.slots);
    GK_LOG("delete fid=%u ok=%d", fid, ok ? 1 : 0);
    pthread_mutex_unlock(&gState.mu);
    if (ta_status) *ta_status = ok ? 0 : -1;
    return ok ? 0 : -1;
}

int sheng_fpc_save_db(sheng_fpc_client *c) {
    (void)c;
    return 0;
}

} // extern "C"
