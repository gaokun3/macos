// SPDX-License-Identifier: GPL-2.0
// Port of gaokun3/linux qcom_qseecom_fpcmd.c, Goodix branch only.
// Keep the upstream pure helpers unchanged and exercise this entire path on host.
#pragma once
#include "GaokunFpAbi.h"
#include <stddef.h>
#include <string.h>
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

namespace gkfp {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
inline u16 get_unaligned_le16(const u8 *p) { return p[0] | p[1] << 8; }
inline u32 get_unaligned_le32(const u8 *p) {
    return get_unaligned_le16(p) | u32(get_unaligned_le16(p+2)) << 16;
}
inline void put_unaligned_le16(u16 v, u8 *p) { p[0] = u8(v); p[1] = u8(v >> 8); }
inline void put_unaligned_le32(u32 v, u8 *p) {
    put_unaligned_le16(u16(v), p);
    put_unaligned_le16(u16(v >> 16), p+2);
}
#include "gaokun3_fpcmd_goodix.h"
static_assert(width == GDX_IMG_WIDTH && height == GDX_IMG_HEIGHT, "geometry");

constexpr unsigned ioSize = 32768;
enum Request : u32 { Write = 1, Read, Init1, Init2 };
enum class Result { Ok, Empty, Invalid, Failed };
enum class State { Idle, Ready, WaitDown, Down, Captured, WaitUp, Fault, Quarantined };

inline void wipe(void *p, size_t n) {
    memset(p, 0, n);
    __asm__ volatile("" : : "r"(p) : "memory");
}

struct Wire {
    u8 *req, *rsp;
    u32 txn, reqSize, rspSize;

    bool build(Request type, u32 device, const u8 *data, u32 len, u32 cap) {
        if (len > ioSize - 0x2c || cap > ioSize - 0x28 || (len && !data)) return false;
        // Windows rounds to the NEXT 64-byte boundary even at an exact multiple.
        reqSize = (len + 0x6c) & ~63u;
        rspSize = (cap + 0x68) & ~63u;
        if (reqSize > ioSize || rspSize > ioSize) return false;
        memset(req, 0, reqSize);
        memset(rsp, 0, rspSize);
        put_unaligned_le32(0x93418, req);
        put_unaligned_le32(len + 0x28, req+4);
        put_unaligned_le32(type, req+8);
        put_unaligned_le32(++txn, req+0x10);
        put_unaligned_le32(device, req+0x18);
        put_unaligned_le32(cap, req+0x1c);
        put_unaligned_le32(len, req+0x28);
        if (len) memcpy(req+0x2c, data, len);
        return true;
    }

    Result parse(Request type, u32 cap, u32 &len) const {
        const u32 total = get_unaligned_le32(rsp);
        len = get_unaligned_le32(rsp+0x1c);
        const u32 logs = get_unaligned_le32(rsp+0x24);
        if (total > rspSize || len > cap || logs > rspSize || total != 0x28 + len + logs ||
            get_unaligned_le32(rsp+8) != type || get_unaligned_le32(rsp+0x10) != txn)
            return Result::Invalid;
        const u32 result = get_unaligned_le32(rsp+4);
        if (type == Read && result == 3) return Result::Empty;
        return result == 2 ? Result::Ok : Result::Failed;
    }
};

// Transport owns the two DMA buffers until shutdown is confirmed.
template<class Transport> struct Sensor {
    Transport &io;
    State state = State::Idle;
    u16 base[10]{}, finger[10]{}, touch = 0, delta = 0, chip = 0;
    uint64_t last = 0;
    bool pending = false;

    Result call(Request type, u32 device, const u8 *data, u32 len, u32 cap, u32 &actual) {
        if (!io.wire.build(type, device, data, len, cap) || !io.send()) return Result::Failed;
        return io.wire.parse(type, cap, actual);
    }

    bool write(u8 cmd, const u8 *data, unsigned len, bool ack = false) {
        u8 frame[GDX_CFG_LEN + GDX_FRAME_OVERHEAD];
        int n = gdx_build_frame(frame, sizeof(frame), cmd >> 4, (cmd >> 1) & 7, data, len);
        if (n < 0) return false;
        if (ack) frame[4] &= ~1;
        u32 actual;
        const auto r = call(Write, 0, frame, n, 0, actual);
        wipe(frame, sizeof(frame));
        last = io.ms();
        return r == Result::Ok;
    }

    Result read(gdx_packet &p, bool image = false) {
        u32 len;
        auto r = call(Read, image ? 9 : 0, nullptr, 0, image ? 0x7000 : 0x60, len);
        if (r != Result::Ok) return r;
        return gdx_parse_packet(io.wire.rsp+0x28, len, &p) ? Result::Invalid : Result::Ok;
    }

    bool nop() {
        const u8 zero[4]{};
        if (!write(0, zero, sizeof(zero))) return false;
        io.sleep(10);
        return true;
    }

    bool command(u8 cmd, const u8 *data, unsigned len, u8 *out, unsigned min, unsigned max) {
        if (!write(cmd, data, len)) return false;
        for (int i = 0; i < 5; ++i) {
            io.sleep(20);
            gdx_packet p;
            auto r = read(p);
            if (r == Result::Failed) return false;
            if (r != Result::Ok || p.cmd != cmd) continue;
            if (p.len < min || p.len > max) return false;
            memcpy(out, p.data, p.len);
            return true;
        }
        return false;
    }

    bool initData(Request type, const char *version, const u8 *otp, const gdx_otp_info *info) {
        u8 payload[GDX_INIT_LEN];
        gdx_init_payload(payload, chip, version, otp, info);
        u32 len;
        auto r = call(type, 0, payload, sizeof(payload), sizeof(payload), len);
        wipe(payload, sizeof(payload));
        return r == Result::Ok && len == GDX_INIT_LEN;
    }

    bool init(u8 *cfg) {
        const u8 zero[2]{}, status[] = {0x55,0x12,0x34,0,0}, idle[] = {1,0x14};
        const u8 id[] = {0,0,0,4,0}, mode[] = {0x14,0}, manual[22] = {9,1};
        u8 version[64]{}, reply[64], dac[8];
        struct Calibration {
            u8 otp[GDX_OTP_LEN];
            gdx_otp_info info;
            ~Calibration() { wipe(this, sizeof(*this)); }
        } cal;
        auto &info = cal.info;
        if (!nop() || !command(0xa8, zero, 2, version, 1, 63) ||
            !nop() || !command(0xae, status, 5, reply, 1, 64) ||
            !nop() || !command(0xa8, zero, 2, reply, 1, 64) ||
            !command(0xa2, idle, 2, reply, 1, 64)) return false;
        io.sleep(2);
        if (!command(0x82, id, 5, reply, 4, 4)) return false;
        chip = get_unaligned_le16(reply+1);
        if (chip != 0x2507 && chip != 0x2508 && chip != 0x2510) return false;
        const char *ver = reinterpret_cast<const char *>(version);
        if (!initData(Init1, ver, nullptr, nullptr) ||
            !command(0xa6, zero, 2, cal.otp, GDX_OTP_LEN, GDX_OTP_LEN) ||
            gdx_parse_otp(cal.otp, &info) || gdx_cfg_patch(cfg, &info)) return false;
        for (unsigned i = 0; i < 4; ++i) put_unaligned_le16(info.dac[i], dac+2*i);
        if (!command(0xa2, idle, 2, reply, 1, 64) || !write(0x70, mode, 2)) return false;
        io.sleep(50);
        if (!command(0x98, dac, 8, reply, 2, 2) || reply[0] != 1 ||
            !command(0x90, cfg, GDX_CFG_LEN, reply, 2, 2) || reply[0] != 1 ||
            !nop() || !command(0xae, status, 5, reply, 1, 64) ||
            !initData(Init2, ver, cal.otp, &info) ||
            !command(0x36, manual, sizeof(manual), reply, GDX_FDT_REPLY_LEN, GDX_FDT_REPLY_LEN))
            return false;
        for (unsigned i = 0; i < 10; ++i) base[i] = get_unaligned_le16(reply+4+2*i);
        delta = info.fdt_delta;
        return true;
    }

    bool arm(bool up) {
        if (io.ms() - last >= 5000 && !nop()) return false;
        u8 payload[GDX_FDT_DOWN_LEN];
        if (up) {
            gdx_fdt_up_payload(payload, finger, touch, delta);
            return write(0x34, payload, GDX_FDT_UP_LEN);
        }
        gdx_fdt_down_payload(payload, base, u16(io.ms() % 60000));
        if (!write(0x32, payload, sizeof(payload), true)) return false;
        for (int i = 0; i < 10; ++i) {
            io.sleep(5);
            gdx_packet p;
            auto r = read(p);
            if (r == Result::Failed) return false;
            if (r != Result::Ok) continue;
            if (p.cmd == 0xb0 && p.len && p.data[0] == 0x32) return true;
            if (gdx_parse_fdt_report(p.cmd, p.data, p.len, &touch, finger) == GDX_FDT_REPORT_DOWN) {
                pending = true;
                return true;
            }
        }
        return false;
    }

    bool poll(unsigned &event) {
        if (pending) {
            pending = false;
            event = GDX_FDT_REPORT_DOWN;
            return true;
        }
        gdx_packet p;
        auto r = read(p);
        if (r == Result::Empty) return true;
        if (r != Result::Ok) return false;
        event = gdx_parse_fdt_report(p.cmd, p.data, p.len, &touch, finger);
        return !event || event == (state == State::WaitDown ? 1u : 2u);
    }

    bool capture(Frame &frame) {
        const u8 image[] = {1,0};
        if ((io.ms() - last >= 5000 && !nop()) || !write(0x24, image, 2)) return false;
        io.sleep(100);
        for (int i = 0; i < 15; ++i) {
            gdx_packet p;
            auto r = read(p, true);
            if (r == Result::Failed) break;
            if (r == Result::Ok && p.cmd == 0x24)
                return !gdx_decode_image(p.data, p.len, frame.sample);
            io.sleep(20);
        }
        return false;
    }

    void forgetPress() {
        pending = false;
        touch = 0;
        wipe(finger, sizeof(finger));
    }

    bool cancel() {
        if (state == State::Idle) return false;
        // An armed MCU can still send the old report until its next command.
        // Synchronize on a distinct manual FDT reply, discarding late reports.
        // Never recalibrate here: the cancelled finger may still be down.
        if (state == State::WaitDown || state == State::WaitUp) {
            const u8 manual[22] = {9,1};
            u8 reply[GDX_FDT_REPLY_LEN];
            if ((io.ms() - last >= 5000 && !nop()) ||
                !command(0x36, manual, sizeof(manual), reply, sizeof(reply), sizeof(reply)))
                return false;
        }
        io.clearResponse();
        forgetPress();
        state = State::Ready;
        return true;
    }

    void lift() {
        // Follow slow drift only after a confirmed lift (Linux gdx_track_base).
        for (unsigned i = 0; i < 10; ++i) {
            int change = int(finger[i]) - base[i];
            if (change > 2 * delta) base[i] = finger[i];
            else if (change >= -2 * delta) base[i] += change / 4;
        }
        forgetPress();
        state = State::Ready;
    }

    bool stop(bool fault) {
        if (state == State::Quarantined) return false;
        bool ok = io.shutdown();
        wipe(base, sizeof(base));
        wipe(finger, sizeof(finger));
        pending = false;
        touch = delta = chip = 0;
        state = ok ? (fault ? State::Fault : State::Idle) : State::Quarantined;
        return ok && !fault;
    }

    bool run(u32 method, unsigned &event, Frame *frame = nullptr) {
        event = 0;
        if (state == State::Quarantined || state == State::Fault) return false;
        switch (method) {
        case Init: {
            u8 cfg[GDX_CFG_LEN];
            bool ok = state == State::Idle && io.load(cfg) && init(cfg);
            wipe(cfg, sizeof(cfg));
            if (!ok) break;
            state = State::Ready;
            return true;
        }
        case ArmDown:
            if (state != State::Ready || !arm(false)) break;
            state = State::WaitDown;
            return true;
        case Poll:
            if ((state != State::WaitDown && state != State::WaitUp) || !poll(event)) break;
            if (event == GDX_FDT_REPORT_DOWN) state = State::Down;
            else if (event == GDX_FDT_REPORT_UP) lift();
            return true;
        case Cancel:
            if (cancel()) return true;
            break;
        case Baseline:
            if (state != State::Ready || !frame || !capture(*frame)) break;
            io.clearResponse();
            return true;
        case Capture:
            if (state != State::Down || !frame) break;
            if (capture(*frame)) {
                io.clearResponse();
                state = State::Captured;
                return true;
            }
            break;
        case ArmUp:
            if (state != State::Captured || !arm(true)) break;
            state = State::WaitUp;
            return true;
        case Shutdown:
            return stop(false);
        }
        return stop(true);
    }
};
} // namespace gkfp
