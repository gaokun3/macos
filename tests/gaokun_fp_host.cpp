// SPDX-License-Identifier: GPL-2.0
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include "../board/gaokun3/native/GaokunFpProtocol.h"
#include "../board/gaokun3/native/GaokunFpScm.h"
#include "../board/gaokun3/touchid/gaokun_capture.h"
using namespace gkfp;

static void otpAndFdt() {
    assert(gdx_crc8(reinterpret_cast<const u8 *>("123456789"), 9) == 0x0b);
    u8 otp[64]{};
    gdx_otp_info info{};
    assert(gdx_parse_otp(otp, &info) == -EINVAL);
    const u8 ft[] = {10,20,30,40};
    memcpy(otp+0x32, ft, 4);
    otp[0x3e] = gdx_crc8(ft, 4);
    otp[0x2a] = 0x34;
    otp[0x2b] = 0xcb;
    otp[0x1b] = 0x22;
    assert(!gdx_parse_otp(otp, &info));
    assert(info.dac[0] == 168 && info.dac[3] == 40 && info.tcode == 128);
    assert(info.fdt_delta == 25 && info.fdt_offset == 2);
    otp[0x3e] ^= 1;
    memcpy(otp+0x2e, ft, 4);
    otp[0x2e] = 42;
    otp[0x16] = gdx_crc8(otp+0x2e, 4);
    otp[0x2b] = 0;
    assert(!gdx_parse_otp(otp, &info) && info.dac[0] == 680 && info.fdt_delta == 21);
    otp[0x16] ^= 1;
    assert(!gdx_parse_otp(otp, &info) && info.dac[0] == 488);
    otp[0x2f] = 0;
    assert(gdx_parse_otp(otp, &info) == -EINVAL);
    u8 cfg[224] = {0x90, 220, 4};
    assert(gdx_cfg_patch(cfg, &info) < 0);

    u16 v[10] = {500, 100, 1024}, mask = 0;
    u8 b[24];
    gdx_fdt_down_payload(b, v, 1234);
    assert(b[0] == 8 && b[3] == 250 && b[7] == 255 && get_unaligned_le16(b+22) == 1234);
    gdx_fdt_up_payload(b, v, 1, 0);
    assert(b[0] == 10 && b[3] == 255 && b[5] == 19);
    b[0] = 2; b[1] = 0;
    assert(!gdx_parse_fdt_report(0x34, b, 24, &mask, v));
    assert(!gdx_parse_fdt_report(0x32, b, 23, &mask, v));
    assert(gdx_parse_fdt_report(0x32, b, 24, &mask, v) == 1);
    assert(mask == 0xff80 && v[0] == 0x1380);
    puts("PASS CRC8 OTP FT/MT/vote DAC tcode config bounds FDT");
}

static void envelopes() {
    u8 b[16], req[128], rsp[128];
    const u8 data[] = {1,0};
    const u8 expected[] = {0xa0,6,0,0xa6,0x25,3,0,1,0,0x82};
    assert(gdx_build_frame(b, sizeof(b), 2, 2, data, 2) == 10);
    assert(!memcmp(b, expected, 10));
    gdx_packet p{};
    for (unsigned i = 0; i < 10; ++i) assert(gdx_parse_packet(b, i, &p));
    b[4] &= ~1;
    assert(!gdx_parse_packet(b, 10, &p) && p.cmd == 0x24 && p.len == 2);
    b[9] ^= 1;
    assert(gdx_parse_packet(b, 10, &p) == -EBADMSG);
    b[9] = 0x88; b[0] = 0xc0; b[3] = 0xc6;
    assert(!gdx_parse_packet(b, 10, &p));
    b[5] = 4;
    assert(gdx_parse_packet(b, 10, &p));
    Wire wire{req, rsp, 0, 0, 0};
    assert(!wire.build(Read, 0, nullptr, 0, UINT32_MAX));
    assert(wire.build(Read, 0, nullptr, 0, 24));
    assert(wire.reqSize == 64 && wire.rspSize == 128 && get_unaligned_le32(req) == 0x93418);
    rsp[0] = 40; rsp[4] = 3; rsp[8] = 2; rsp[16] = 1;
    u32 len;
    assert(wire.parse(Read, 24, len) == Result::Empty);
    rsp[4] = 2;
    assert(wire.parse(Read, 24, len) == Result::Ok);
    rsp[16]++;
    assert(wire.parse(Read, 24, len) == Result::Invalid);
    rsp[16]--; rsp[36] = 255;
    assert(wire.parse(Read, 24, len) == Result::Invalid);
    puts("PASS Milan checksums truncation TA padding transaction log bounds");
}

static void scm() {
    assert(dma32(0xffc00000, imageSize) && !dma32(0xffc00001, imageSize));
    assert(!dma32(0x100000000ull, 1) && !dma32(0, 64));
    Reply reply{};
    Call start{appStart,3,0,3669575,0x80000000,0};
    unsigned calls = 0;
    auto monitor = [&](Call c, Reply &r) {
        if (calls++) {
            assert(c.fn == 0x72000203 && c.a == 0x1234 && c.b == 1 && c.args == 2);
            r = {0,0xee01,42};
        } else r = {1,0xee02,0x1234};
        return true;
    };
    assert(invoke(monitor, start, reply) == Outcome::Success && calls == 2 && reply.data == 42);
    calls = 0;
    auto loop = [&](Call, Reply &r) { ++calls; r = {1,0xee02,1}; return true; };
    assert(invoke(loop, start, reply) == Outcome::Uncertain && calls == 258);
    auto invalid = [](Call, Reply &r) { r = {1,0xee02,1ull<<32}; return true; };
    assert(invoke(invalid, start, reply) == Outcome::Uncertain);
    puts("PASS DMA32 boundaries listener failure resume limit invalid ID");
}

// A scripted TA, with a synthetic register table and image. No device data.
struct Mock {
    u8 req[ioSize]{}, rsp[ioSize]{};
    Wire wire{req,rsp,0,0,0};
    unsigned step = 0, stops = 0, reads = 0;
    u8 cmd = 0, late = 0;
    bool fail = false, stuck = false, early = false;
    uint64_t ms() { return 1000; }
    void sleep(unsigned) {}
    bool load(u8 *cfg) {
        memset(cfg, 0, 224);
        cfg[0] = 0x90; cfg[1] = 16; cfg[2] = 16;
        const u16 regs[] = {0x220,0x236,0x238,0x23a};
        for (int i = 0; i < 4; ++i) put_unaligned_le16(regs[i], cfg+16+4*i);
        return true;
    }
    bool shutdown() { ++stops; return !stuck; }
    void clearResponse() { wipe(rsp, ioSize); }
    bool send() {
        if (fail) return false;
        assert(get_unaligned_le32(req) == 0x93418 && get_unaligned_le32(req+16) == wire.txn);
        auto type = req[8];
        u8 *data = req+0x2c;
        u8 *out = rsp+0x28;
        u32 len = 0;
        rsp[4] = 2;
        rsp[8] = type;
        put_unaligned_le32(wire.txn, rsp+16);
        if (type == Init1 || type == Init2) {
            assert(data[0] == 14 && get_unaligned_le16(data+4) == 0x2510);
            assert(data[0x72] == (type == Init1 ? 0 : 21));
            len = GDX_INIT_LEN;
        } else if (type == Write) {
            const u8 sequence[] = {0,0xa8,0,0xae,0,0xa8,0xa2,0x82,0xa6,0xa2,0x70,
                                   0x98,0x90,0,0xae,0x36};
            cmd = data[4] & ~1;
            if (step < sizeof sequence) assert(sequence[step++] == cmd);
            else assert(cmd == 0x32 || cmd == 0x24 || cmd == 0x34 || cmd == 0x36);
            assert(bool(data[4]&1) == (cmd != 0x32));
            if (cmd == 0x90) {
                assert(get_unaligned_le16(data+7+18) == 24);
                assert(get_unaligned_le16(data+7+222) == gdx_cfg_checksum(data+7));
            }
            reads = 0;
        } else {
            assert(type == Read);
            static u8 payload[GDX_IMG_DATA_LEN];
            memset(payload, 0, sizeof(payload));
            payload[0] = 1;
            unsigned n = 2;
            u8 reply = cmd;
            if (cmd == 0x82) { n = 4; payload[1] = 0x10; payload[2] = 0x25; }
            if (cmd == 0xa6) {
                n = 64;
                for (u8 i = 0; i < 4; ++i) payload[0x32+i] = i+1;
                payload[0x3e] = gdx_crc8(payload+0x32, 4);
            }
            if (cmd == 0x36) {
                n = 24;
                if (late) { reply = late; late = 0; }
            }
            if (cmd == 0x32 && !early && !reads++) { reply = 0xb0; payload[0] = 0x32; }
            if (reply == 0x32 || reply == 0x34) {
                n = 24;
                put_unaligned_le16(reply == 0x32 ? 2 : 512, payload);
                payload[2] = 3;
            }
            if (cmd == 0x24) {
                assert(req[0x18] == 9 && wire.rspSize == 0x7040);
                n = GDX_IMG_DATA_LEN;
                payload[0] = 0;
                payload[5+6*240+1] = 18;
            }
            if (cmd == 0x24 && !reads++) rsp[4] = 3;
            else {
                len = gdx_build_frame(out, wire.rspSize-40, reply>>4, (reply>>1)&7, payload, n);
                out[4] &= ~1;
                if (cmd == 0x24) { out[0] = 0xc0; out[3] += 32; out[len-1] = 0x88; }
            }
        }
        put_unaligned_le32(len, rsp+0x1c);
        put_unaligned_le32(40+len, rsp);
        return true;
    }
};

static void session(bool early) {
    Mock io;
    io.early = early;
    Sensor<Mock> s{io};
    Frame frame{};
    unsigned event;
    assert(s.run(Init,event) && s.chip == 0x2510);
    assert(s.run(ArmDown,event) && s.pending == early);
    assert(s.run(Poll,event) && event == 1);
    assert(s.run(Capture,event,&frame) && frame.sample[0] == 6);
    for (auto b : io.rsp) assert(!b);
    assert(s.run(ArmUp,event) && s.run(Poll,event) && event == 2);
    assert(s.run(Shutdown,event) && io.stops == 1 && s.state == State::Idle);
    puts(early ? "PASS early FDT report + image + lift" : "PASS INIT ACK FDT image retry decode scrub lift shutdown");
}

static void repeated() {
    Mock io;
    Sensor<Mock> s{io};
    Frame frame{};
    unsigned e;
    assert(s.run(Init,e) && s.run(Baseline,e,&frame) && frame.sample[0] == 6);
    for (unsigned i = 0; i < 15; ++i) {
        io.early = i & 1;
        assert(s.run(ArmDown,e));
        if (!io.early) io.late = 0x32;
        assert(s.run(Cancel,e) && !s.pending && !io.late);
        assert(s.run(ArmDown,e) && s.run(Poll,e) && e == 1);
        assert(s.run(Capture,e,&frame) && frame.sample[0] == 6);
        assert(s.run(ArmUp,e) && s.run(Poll,e) && e == 2);
        assert(!s.touch && s.state == State::Ready && !io.stops);
    }
    for (int phase = 0; phase < 3; ++phase) {
        assert(s.run(ArmDown,e) && s.run(Poll,e) && e == 1);
        if (phase > 0) assert(s.run(Capture,e,&frame));
        if (phase > 1) assert(s.run(ArmUp,e));
        if (phase > 1) io.late = 0x34;
        assert(s.run(Cancel,e) && !s.touch && !s.pending && !io.stops && !io.late);
    }
    assert(s.run(Shutdown,e) && io.stops == 1);
    puts("PASS baseline, 15 presses, cancel/re-arm, single TA lifetime");
}

// Run the user-space poll loop against the same protocol state machine.
struct Client {
    Sensor<Mock> &sensor;
    enum Mode { Normal, NoFinger, NoLift, StopDown, StopCapture, StopUp, BadEvent } mode;
    bool stop = false;
    unsigned cancels = 0, captures = 0;
    uint64_t elapsed = 0;
    bool cancelled() const { return stop; }
    uint64_t nowMs() const { return elapsed; }
    void idle() { elapsed += 25; }
    void prompt(bool up) const {
        assert(sensor.state == (up ? State::WaitUp : State::WaitDown));
    }
    bool call(Method op, Frame *out = nullptr, uint64_t *result = nullptr) {
        if (op == Poll) {
            *result = 0;
            if ((mode == NoFinger && sensor.state == State::WaitDown) ||
                (mode == NoLift && sensor.state == State::WaitUp)) return true;
            if (mode == BadEvent) { *result = 2; return true; }
        }
        unsigned event;
        if (!sensor.run(op, event, out)) return false;
        if (result) *result = event;
        if (op == Capture) ++captures;
        if (op == Cancel) ++cancels;
        if ((op == Poll && event == 1 && mode == StopDown) ||
            (op == Capture && mode == StopCapture) ||
            (op == ArmUp && mode == StopUp)) stop = true;
        return true;
    }
};

static void captureLoop() {
    Mock io;
    Sensor<Mock> sensor{io};
    Frame frame{};
    unsigned event;
    assert(sensor.run(Init, event));
    Client stopped{sensor, Client::Normal};
    stopped.stop = true;
    assert(!capturePress(stopped, frame) && !stopped.cancels && sensor.state == State::Ready);
    const Client::Mode modes[] = {Client::NoFinger, Client::NoLift, Client::StopDown,
                                  Client::StopCapture, Client::StopUp, Client::BadEvent};
    for (auto mode : modes) {
        Client client{sensor, mode};
        assert(!capturePress(client, frame));
        assert(client.cancels == 1 && sensor.state == State::Ready && !io.stops);
        bool captured = mode == Client::NoLift || mode == Client::StopCapture || mode == Client::StopUp;
        assert(client.captures == unsigned(captured));
        if (mode == Client::NoFinger || mode == Client::NoLift) assert(client.elapsed == 30000);
        Client retry{sensor, Client::Normal};
        assert(capturePress(retry, frame) && retry.captures == 1 && !retry.cancels);
        assert(frame.sample[0] == 6 && sensor.state == State::Ready);
    }
    assert(sensor.run(Shutdown, event) && io.stops == 1);
    puts("PASS diagnostic poll loop, down/lift timeout, signal cancellation and retry");
}

static void failures() {
    Mock io;
    Sensor<Mock> s{io};
    unsigned event;
    assert(s.run(Init,event));
    assert(!s.run(Capture,event) && s.state == State::Fault && io.stops == 1);
    assert(!s.run(Init,event) && io.stops == 1);
    Mock lost;
    Sensor<Mock> cancelling{lost};
    assert(cancelling.run(Init,event) && cancelling.run(ArmDown,event));
    lost.fail = true;
    assert(!cancelling.run(Cancel,event) && lost.stops == 1);
    assert(cancelling.state == State::Fault && !cancelling.run(ArmDown,event));
    Mock bad;
    Sensor<Mock> other{bad};
    bad.fail = bad.stuck = true;
    assert(!other.run(Init,event) && other.state == State::Quarantined);
    assert(!other.stop(false) && !other.run(Init,event) && bad.stops == 1);
    puts("PASS fail-closed invalid transition transport failure quarantine");
}

int main() {
    otpAndFdt();
    envelopes();
    scm();
    session(false);
    session(true);
    repeated();
    captureLoop();
    failures();
}
