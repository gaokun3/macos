// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum { GkIrisMinEdge = 128, GkIrisMaxEdge = 4096 };
static inline bool gk_iris_dimensions(uint32_t w,uint32_t h) {
    return w>=GkIrisMinEdge && h>=GkIrisMinEdge && w<=GkIrisMaxEdge && h<=GkIrisMaxEdge;
}

struct gk_queue_slot {
    uint32_t iova, bytes;
    uint64_t timestamp;
};
// One owner per VPU stream, protected by the QcomIrisDevice lock.
// Slot counts match the upstream media client's bounds.
struct gk_gen1_state {
    struct gk_queue_slot input[8], output[32];
    uint32_t expected, ack_error, sent_flush, release_iova;
    uint32_t next_width, next_height, depth, next_count;
    uint32_t crop_left, crop_top, crop_width, crop_height;
    uint32_t profile, level, color, progressive;
    uint64_t rate_window_ms;
    uint32_t queued_frames, queued_bytes, queued_peak_bytes;
    uint32_t measured_fps, measured_bps, measured_peak_bytes;
#ifdef GK3_IRIS_AVC
    uint32_t encRaw,encCapacity,arpAddress;
    bool arp,encFlushed;
#endif
    bool loaded, streaming, closing, flushing, changing, order_selected, configured, seeking, rate_measured;
};
