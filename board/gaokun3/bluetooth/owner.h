// SPDX-License-Identifier: BSD-2-Clause-Patent
// All operations run on the bootstrap job's serial dispatch queue.
// This diagnostic kernel supports one power cycle per boot.
static int claimed, finished, stopping, quiesced, parked;
static uint64_t deadline_ms;
static void release_cycle(void) {
    if (claimed) drop_control();
    claimed = 0;
    finished = 1;
}
static int check_ready(void) {
    if (phase() != 2 || state() != 0 || check_firmware()) return EIO;
    return 0;
}
static int start_cycle(void) {
    if (finished || stopping) return ENETDOWN;
    if (claimed) {
        int result = check_ready();
        if (!result && parked) {
            result = standby_transition(0);
            if (!result) parked = 0;
        }
        if (result && result != EBUSY) release_cycle();
        return result;
    }
    if (!allowed()) return EPERM;
    int error = open_control();
    if (error) return error;
    claimed = 1;
    error = power_on();
    if (!error) error = check_ready();
    if (error) release_cycle();
    return error;
}
static int end_cycle(void) {
    if (stopping) return ENETDOWN;
    if (finished || !claimed) return ENETDOWN;
    int rc = check_ready();
    if (rc || parked) return rc;
    rc = standby_transition(1);
    if (!rc) parked = 1;
    else if (rc != EBUSY) release_cycle();
    return rc;
}

// Run only on the same serial queue as the XPC handlers. Do not stall
// that queue waiting for the last tty client. Repeated TERM cannot extend
// the grace period. Closing the fd is the driver's cancellation path.
static void begin_stop(uint64_t now) {
    if (stopping) return;
    stopping = 1;
    deadline_ms = now > UINT64_MAX - 8000 ? UINT64_MAX : now + 8000;
}
static int stop_tick(uint64_t now) {
    if (!stopping) return EINVAL;
    if (!claimed) return 0;
    int value = phase();
    if (value == 6 && state() == ENETDOWN) {
        release_cycle();
        return 0;
    }
    int result = 0;
    if (now >= deadline_ms) result = ETIMEDOUT;
    else if (value == 2 && !quiesced) {
        result = request_shutdown();
        if (result == EBUSY) return EAGAIN;
        if (!result) quiesced = 1;
    } else if (value != 2 && value != 4 && value != 5 && value != 6) {
        result = EIO;
    }
    if (!result) return EAGAIN;
    release_cycle();
    return result;
}
