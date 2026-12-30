// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for GaokunSlpiVfs.h and GaokunSlpiQmi.h.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "GaokunSlpiQmi.h"
#include "GaokunSlpiVfs.h"

namespace {

using namespace gaokun::slpi_vfs;
using namespace gaokun::slpi_qmi;

// Minimal synthetic GK3SVFS1 pack builder for offline unit testing.
std::vector<uint8_t> makeTestPack(const std::vector<std::pair<const char *, std::vector<uint8_t>>> &files) {
    const uint32_t n = static_cast<uint32_t>(files.size());
    const uint32_t entriesOff = kPackHeaderBytes;
    const uint32_t dataOff = (entriesOff + n * kPackEntryBytes + 7u) & ~7u;
    std::vector<uint8_t> strBlob, fileBlob;
    std::vector<uint32_t> pOffs, pLens, dOffs, dLens;
    for (const auto &f : files) {
        const uint32_t pl = static_cast<uint32_t>(strlen(f.first));
        pOffs.push_back(dataOff + static_cast<uint32_t>(strBlob.size()));
        pLens.push_back(pl);
        strBlob.insert(strBlob.end(), f.first, f.first + pl);
        strBlob.push_back(0u);
    }
    while ((dataOff + strBlob.size()) & 7u) strBlob.push_back(0u);
    const uint32_t fileBase = dataOff + static_cast<uint32_t>(strBlob.size());
    for (const auto &f : files) {
        if (!f.second.empty()) {
            while ((fileBase + fileBlob.size()) & 7u) fileBlob.push_back(0u);
            dOffs.push_back(fileBase + static_cast<uint32_t>(fileBlob.size()));
            dLens.push_back(static_cast<uint32_t>(f.second.size()));
            fileBlob.insert(fileBlob.end(), f.second.begin(), f.second.end());
        } else {
            dOffs.push_back(0u);
            dLens.push_back(0u);
        }
    }
    while ((fileBase + fileBlob.size()) & 7u) fileBlob.push_back(0u);
    const uint32_t total = fileBase + static_cast<uint32_t>(fileBlob.size());
    std::vector<uint8_t> pack(total, 0u);
    memcpy(pack.data(), "GK3SVFS1", 8);
    gaokun::slpi_vfs::wr32(pack.data() + 8u, kPackVersion);
    gaokun::slpi_vfs::wr32(pack.data() + 12u, 0u);
    gaokun::slpi_vfs::wr32(pack.data() + 16u, n);
    gaokun::slpi_vfs::wr32(pack.data() + 20u, entriesOff);
    gaokun::slpi_vfs::wr32(pack.data() + 24u, dataOff);
    gaokun::slpi_vfs::wr32(pack.data() + 28u, total);
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t *e = pack.data() + entriesOff + i * kPackEntryBytes;
        gaokun::slpi_vfs::wr32(e + 0u, pOffs[i]);
        gaokun::slpi_vfs::wr32(e + 4u, pLens[i]);
        gaokun::slpi_vfs::wr32(e + 8u, dOffs[i]);
        gaokun::slpi_vfs::wr32(e + 12u, dLens[i]);
    }
    memcpy(pack.data() + dataOff, strBlob.data(), strBlob.size());
    memcpy(pack.data() + fileBase, fileBlob.data(), fileBlob.size());
    return pack;
}

std::vector<uint8_t> packInbufs(const std::vector<IoBuf> &inb, const std::vector<uint32_t> &outReq = {}) {
    std::vector<uint8_t> dst;
    for (const auto &b : inb) {
        uint8_t len4[4];
        gaokun::slpi_vfs::wr32(len4, b.s);
        dst.insert(dst.end(), len4, len4 + 4);
        if (b.s > 0u) {
            while (dst.size() & 7u) dst.push_back(0u);
            dst.insert(dst.end(), b.p, b.p + b.s);
        }
    }
    for (uint32_t ol : outReq) {
        uint8_t len4[4];
        gaokun::slpi_vfs::wr32(len4, ol);
        dst.insert(dst.end(), len4, len4 + 4);
    }
    return dst;
}

uint32_t makeSc(uint32_t method, uint32_t nIn, uint32_t nOut) {
    return ((method & 0x1fu) << 24) | ((nIn & 0xffu) << 16) | ((nOut & 0xffu) << 8);
}

void testPathNormalization() {
    char out[224];
    // Windows-built qcslpi8280.mbn appends trailing '\r' to every path segment!
    assert(normalizePath("/usr/lib/qcom/adsp", "/vendor\r/etc\r/sensors\r/sns_reg_config\r", out, sizeof(out)));
    assert(strcmp(out, "/vendor/etc/sensors/sns_reg_config") == 0);

    assert(normalizePath("/usr/lib/qcom/adsp", "RSCS.bin\r", out, sizeof(out)));
    assert(strcmp(out, "/usr/lib/qcom/adsp/RSCS.bin") == 0);

    assert(normalizePath("/", "/system/vendor/etc/sensors/config/8280_qrd_tcs3701.json\r", out, sizeof(out)));
    assert(strcmp(out, "/vendor/etc/sensors/config/8280_qrd_tcs3701.json") == 0);

    assert(normalizePath("/", "/mnt/vendor/persist/sensors/registry/registry\r", out, sizeof(out)));
    assert(strcmp(out, "/persist/sensors/registry/registry") == 0);

    // '..' clamping at root
    assert(normalizePath("/usr/lib", "../../../../etc/./foo", out, sizeof(out)));
    assert(strcmp(out, "/etc/foo") == 0);

    // Reject control characters other than '\r'
    assert(!normalizePath("/", "/vendor/\x01" "bad", out, sizeof(out)));
    assert(!normalizePath("/", "/vendor/bad", out, 4)); // too small
}

void testPackValidationAndVfs() {
    auto bytes = makeTestPack({
        {"/persist/sensors/registry/registry/registry", {}},
        {"/sys/devices/soc0/soc_id", {'4', '4', '9', '\n'}},
        {"/usr/lib/qcom/adsp/RSCS.bin", {0x11u, 0x22u, 0x33u, 0x44u, 0x55u}},
        {"/vendor/etc/sensors/config/a.json", {'{', '}', '\n'}},
        {"/vendor/etc/sensors/config/b.json", {'{', '"', 'x', '"', ':', '1', '}', '\n'}},
        {"/vendor/etc/sensors/sns_reg_config", {'v', 'e', 'r', '=', '1', '\n', 'k', '=', '2', '\n'}},
    });

    Pack pack{};
    assert(pack.mount(bytes.data(), static_cast<uint32_t>(bytes.size())));
    assert(pack.count() == 6u);
    assert(pack.findFile("/usr/lib/qcom/adsp/RSCS.bin") == 2);
    assert(pack.findFile("/missing") < 0);
    assert(pack.dirExists("/"));
    assert(pack.dirExists("/vendor/etc/sensors/config"));
    assert(pack.dirExists("/persist/sensors/registry/registry"));
    assert(!pack.dirExists("/vendor/etc/sensors/config/a.json"));

    // Corruption rejections
    Pack bad{};
    assert(!bad.mount(bytes.data(), 32u));
    auto trunc = bytes;
    trunc.pop_back();
    assert(!bad.mount(trunc.data(), static_cast<uint32_t>(trunc.size())));
    auto badMagic = bytes;
    badMagic[0] = 'X';
    assert(!bad.mount(badMagic.data(), static_cast<uint32_t>(badMagic.size())));
    auto unsorted = makeTestPack({
        {"/z/file", {1}},
        {"/a/file", {2}},
    });
    assert(!bad.mount(unsorted.data(), static_cast<uint32_t>(unsorted.size())));

    // Full FastRPC wire round-trip on Session
    Session sess{};
    sess.init(&pack);
    std::vector<uint8_t> outEnc(8192u, 0u);
    std::vector<uint8_t> scratch(4096u, 0u);
    uint32_t res = 999u, olen = 0;

    // 1. localctl_open("apps_std") -> handle 1
    {
        uint8_t hdr[8];
        gaokun::slpi_vfs::wr32(hdr, 9u);
        gaokun::slpi_vfs::wr32(hdr + 4, 32u);
        const char name[] = "apps_std";
        auto in = packInbufs({{hdr, 8u}, {reinterpret_cast<const uint8_t *>(name), sizeof(name)}}, {8u, 32u});
        sess.dispatchReverse(0u, makeSc(0u, 2u, 2u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess && olen > 0u);
        DecodedCall resp{};
        assert(decodeInbufs(outEnc.data(), olen, 2u, 0u, resp));
        assert(gaokun::slpi_vfs::rd32(resp.in[0].p) == kHandleAppsStd);
    }

    // 2. localctl_open("unknown_mod") -> -5
    {
        uint8_t hdr[8];
        gaokun::slpi_vfs::wr32(hdr, 8u);
        gaokun::slpi_vfs::wr32(hdr + 4, 16u);
        const char name[] = "unknown";
        auto in = packInbufs({{hdr, 8u}, {reinterpret_cast<const uint8_t *>(name), sizeof(name)}}, {8u, 16u});
        sess.dispatchReverse(0u, makeSc(0u, 2u, 2u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeENoSuchInterface);
    }

    // 3. fopen_with_env("ADSP_LIBRARY_PATH", ";", "RSCS.bin\r", "rb") -> fd
    uint32_t rscsFd = 0;
    {
        uint8_t dummy[16]{};
        const char env[] = "ADSP_LIBRARY_PATH";
        const char delim[] = ";";
        const char fn[] = "RSCS.bin\r";
        const char mode[] = "rb";
        auto in = packInbufs({
            {dummy, 16u},
            {reinterpret_cast<const uint8_t *>(env), sizeof(env)},
            {reinterpret_cast<const uint8_t *>(delim), sizeof(delim)},
            {reinterpret_cast<const uint8_t *>(fn), sizeof(fn)},
            {reinterpret_cast<const uint8_t *>(mode), sizeof(mode)},
        }, {4u});
        sess.dispatchReverse(1u, makeSc(19u, 5u, 1u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
        DecodedCall resp{};
        assert(decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        rscsFd = gaokun::slpi_vfs::rd32(resp.in[0].p);
        assert(rscsFd >= 1u);
    }

    // 4. Write mode refused (read-only VFS)
    {
        uint8_t dummy[8]{};
        const char fn[] = "/persist/sensors/registry/registry/new";
        const char mode[] = "wb";
        auto in = packInbufs({
            {dummy, 8u},
            {reinterpret_cast<const uint8_t *>(fn), sizeof(fn)},
            {reinterpret_cast<const uint8_t *>(mode), sizeof(mode)},
        }, {4u});
        sess.dispatchReverse(1u, makeSc(0u, 3u, 1u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeEUnsupported && sess.diag.refusedCnt == 1u);
    }

    // 5. flen (method 10), fread (method 4), ftell (method 8), fseek (method 9), fclose (method 3)
    {
        uint8_t fd4[4];
        gaokun::slpi_vfs::wr32(fd4, rscsFd);
        auto in = packInbufs({{fd4, 4u}}, {8u});
        sess.dispatchReverse(1u, makeSc(10u, 1u, 1u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
        DecodedCall resp{};
        assert(decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        assert(gaokun::slpi_vfs::rd64(resp.in[0].p) == 5ULL);

        // fread 8 bytes from 5-byte file -> n=5, eof=1, tail zero-padded
        uint8_t rdArgs[8];
        gaokun::slpi_vfs::wr32(rdArgs, rscsFd);
        gaokun::slpi_vfs::wr32(rdArgs + 4, 8u);
        auto rin = packInbufs({{rdArgs, 8u}}, {8u, 8u});
        sess.dispatchReverse(1u, makeSc(4u, 1u, 2u), rin.data(), static_cast<uint32_t>(rin.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
        assert(decodeInbufs(outEnc.data(), olen, 2u, 0u, resp));
        assert(gaokun::slpi_vfs::rd32(resp.in[0].p) == 5u && gaokun::slpi_vfs::rd32(resp.in[0].p + 4) == 1u);
        assert(resp.in[1].s == 8u && resp.in[1].p[0] == 0x11u && resp.in[1].p[4] == 0x55u && resp.in[1].p[5] == 0u);

        // ftell == 5
        sess.dispatchReverse(1u, makeSc(8u, 1u, 1u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess && decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        assert(gaokun::slpi_vfs::rd32(resp.in[0].p) == 5u);

        // fseek SEEK_SET 2 -> ftell == 2
        uint8_t sk[12];
        gaokun::slpi_vfs::wr32(sk, rscsFd);
        gaokun::slpi_vfs::wr32(sk + 4, 2u);
        gaokun::slpi_vfs::wr32(sk + 8, 0u);
        auto sin = packInbufs({{sk, 12u}});
        sess.dispatchReverse(1u, makeSc(9u, 1u, 0u), sin.data(), static_cast<uint32_t>(sin.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
        uint32_t pos = 0;
        assert(sess.tell(rscsFd, pos) == kAeeSuccess && pos == 2u);

        // fclose
        sess.dispatchReverse(1u, makeSc(3u, 1u, 0u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
        assert(sess.close(rscsFd) == kAeeEFailed); // double close rejected
    }

    // 6. opendir / readdir / closedir on /vendor/etc/sensors/config\r -> a.json, b.json, EOF
    {
        uint8_t hdr[4]{};
        const char dp[] = "/vendor/etc/sensors/config\r";
        auto in = packInbufs({{hdr, 4u}, {reinterpret_cast<const uint8_t *>(dp), sizeof(dp)}}, {8u});
        sess.dispatchReverse(1u, makeSc(26u, 2u, 1u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
        DecodedCall resp{};
        assert(decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        const uint64_t dh = gaokun::slpi_vfs::rd64(resp.in[0].p);
        assert(dh >= 1ULL);

        uint8_t dh8[8];
        gaokun::slpi_vfs::wr64(dh8, dh);
        auto din = packInbufs({{dh8, 8u}}, {264u});

        sess.dispatchReverse(1u, makeSc(28u, 1u, 1u), din.data(), static_cast<uint32_t>(din.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess && decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        assert(gaokun::slpi_vfs::rd32(resp.in[0].p + 260u) == 0u);
        assert(strcmp(reinterpret_cast<const char *>(resp.in[0].p + 4u), "a.json") == 0);

        sess.dispatchReverse(1u, makeSc(28u, 1u, 1u), din.data(), static_cast<uint32_t>(din.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess && decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        assert(gaokun::slpi_vfs::rd32(resp.in[0].p + 260u) == 0u);
        assert(strcmp(reinterpret_cast<const char *>(resp.in[0].p + 4u), "b.json") == 0);

        sess.dispatchReverse(1u, makeSc(28u, 1u, 1u), din.data(), static_cast<uint32_t>(din.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess && decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        assert(gaokun::slpi_vfs::rd32(resp.in[0].p + 260u) == 1u); // EOF

        auto cin = packInbufs({{dh8, 8u}});
        sess.dispatchReverse(1u, makeSc(27u, 1u, 0u), cin.data(), static_cast<uint32_t>(cin.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
    }

    // 7. Extended method 31 (stat) on file & dir
    {
        uint8_t extHdr[8]{};
        gaokun::slpi_vfs::wr32(extHdr, 31u);
        const char sp[] = "/system/vendor/etc/sensors/sns_reg_config\r";
        auto in = packInbufs({{extHdr, 8u}, {reinterpret_cast<const uint8_t *>(sp), sizeof(sp)}}, {96u});
        sess.dispatchReverse(1u, makeSc(31u, 2u, 1u), in.data(), static_cast<uint32_t>(in.size()),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeSuccess);
        DecodedCall resp{};
        assert(decodeInbufs(outEnc.data(), olen, 1u, 0u, resp));
        assert(gaokun::slpi_vfs::rd32(resp.in[0].p + 24u) == 0100444u);
        assert(gaokun::slpi_vfs::rd64(resp.in[0].p + 40u) == 10ULL);
    }

    // 8. Truncated / malformed input blob -> kAeeEBadParm without OOB
    {
        uint8_t junk[3] = {0xffu, 0xffu, 0xffu};
        sess.dispatchReverse(1u, makeSc(4u, 1u, 2u), junk, sizeof(junk),
                             outEnc.data(), static_cast<uint32_t>(outEnc.size()),
                             scratch.data(), static_cast<uint32_t>(scratch.size()), res, olen);
        assert(res == kAeeEBadParm);
    }
}

std::vector<uint8_t> buildIndicationQmi(uint16_t msgId, Suid suid, uint32_t evtMsgId,
                                        const uint8_t *payload, uint32_t payLen,
                                        bool suidAfterEvent = false) {
    uint8_t suidBuf[24];
    PbWriter ws{suidBuf, 0, sizeof(suidBuf), false};
    ws.putTag(1u, 1u); ws.putFixed64(suid.lo);
    ws.putTag(2u, 1u); ws.putFixed64(suid.hi);

    uint8_t evtBuf[256];
    PbWriter we{evtBuf, 0, sizeof(evtBuf), false};
    we.putTag(1u, 5u); we.putFixed32(evtMsgId);
    we.putTag(2u, 1u); we.putFixed64(12345678ULL);
    we.putBytes(3u, payload, payLen);

    uint8_t pb[320];
    PbWriter wp{pb, 0, sizeof(pb), false};
    if (!suidAfterEvent) wp.putBytes(1u, suidBuf, ws.pos);
    wp.putBytes(2u, evtBuf, we.pos);
    if (suidAfterEvent) wp.putBytes(1u, suidBuf, ws.pos);
    assert(!ws.err && !we.err && !wp.err);

    // QMI Indication: 7B hdr + TLV 0x01 (client_id u64) + TLV 0x02 ([u16 len][pb])
    const uint32_t tlv1 = 3u + 8u;
    const uint32_t tlv2 = 3u + 2u + wp.pos;
    std::vector<uint8_t> qmi(kQmiHeaderBytes + tlv1 + tlv2, 0u);
    qmi[0] = kQmiTypeInd;
    gaokun::slpi_qmi::wr16(qmi.data() + 1u, 7u);
    gaokun::slpi_qmi::wr16(qmi.data() + 3u, msgId);
    gaokun::slpi_qmi::wr16(qmi.data() + 5u, static_cast<uint16_t>(tlv1 + tlv2));
    uint32_t off = kQmiHeaderBytes;
    qmi[off++] = 0x01u; gaokun::slpi_qmi::wr16(qmi.data() + off, 8u); off += 2u;
    gaokun::slpi_qmi::wr64(qmi.data() + off, 0x1122334455667788ULL); off += 8u;
    qmi[off++] = 0x02u; gaokun::slpi_qmi::wr16(qmi.data() + off, static_cast<uint16_t>(2u + wp.pos)); off += 2u;
    gaokun::slpi_qmi::wr16(qmi.data() + off, static_cast<uint16_t>(wp.pos)); off += 2u;
    memcpy(qmi.data() + off, pb, wp.pos);
    return qmi;
}

void testQmiCodecAndTcs3701() {
    // 1. Pure-integer IEEE-754 f32BitsToMilli
    int32_t mv = 0;
    uint32_t mlux = 0;
    assert(f32BitsToMilli(0x00000000u, mv) && mv == 0);
    assert(f32BitsToMilli(0x80000000u, mv) && mv == 0);
    assert(f32BitsToMilli(0x00000001u, mv) && mv == 0); // subnormal
    assert(f32BitsToMilli(0x3f800000u, mv) && mv == 1000);       // 1.0f
    assert(f32BitsToMilli(0x3fc00000u, mv) && mv == 1500);       // 1.5f
    assert(f32BitsToMilli(0x437ac000u, mv) && mv == 250750);     // 250.75f
    assert(f32BitsToMilli(0xc11ccccdu, mv) && mv == -9800);      // -9.8f
    assert(f32BitsToMilli(0x47c35000u, mv) && mv == 100000000);  // 100000.0f
    assert(f32BitsToMilli(0x50000000u, mv) && mv == 100000000);  // clamp high
    assert(!f32BitsToMilli(0x7f800000u, mv));                    // +Inf
    assert(!f32BitsToMilli(0x7fc00001u, mv));                    // NaN
    assert(f32BitsToMilliLux(0x437ac000u, mlux) && mlux == 250750u);
    assert(!f32BitsToMilliLux(0xbf800000u, mlux));               // negative rejected

    // 2. Request encoders & buggy SUID refusal
    uint8_t req[320];
    uint32_t rlen = encodeSuidLookup(req, sizeof(req), 1u, "ambient_light", false);
    assert(rlen > kQmiHeaderBytes);
    QmiView qv{};
    assert(parseQmiHeader(req, rlen, qv) && qv.type == kQmiTypeReq && qv.msgId == kQmiMsgControl);
    assert(encodeEnableCont(req, sizeof(req), 2u, kBuggyTcs3701Als) == 0u);
    assert(encodeEnableOnChange(req, sizeof(req), 2u, kBuggyTcs3701Als) == 0u);

    const Suid goodAls{0x123456789abcdef0ULL, 0x0fedcba987654321ULL};
    assert(encodeAttrReq(req, sizeof(req), 3u, goodAls) > kQmiHeaderBytes);
    assert(encodeEnableCont(req, sizeof(req), 4u, goodAls, kRate2HzBits) > kQmiHeaderBytes);
    assert(encodeDisable(req, sizeof(req), 5u, goodAls) > kQmiHeaderBytes);

    // 3. SscTracker: buggy TCS3701 SUID FIRST + valid continuous SUID SECOND (with out-of-order SUID field!)
    SscTracker tr{};
    uint8_t suidPay[128];
    {
        PbWriter w{suidPay, 0, sizeof(suidPay), false};
        const char dt[] = "ambient_light";
        w.putBytes(1u, dt, static_cast<uint32_t>(sizeof(dt) - 1u));
        auto addUid = [&](Suid u) {
            uint8_t ub[24];
            PbWriter wu{ub, 0, sizeof(ub), false};
            wu.putTag(1u, 1u); wu.putFixed64(u.lo);
            wu.putTag(2u, 1u); wu.putFixed64(u.hi);
            w.putBytes(2u, ub, wu.pos);
        };
        addUid(kBuggyTcs3701Als);
        addUid(goodAls);
        auto ind = buildIndicationQmi(kQmiMsgRepSmall, kSuidLookup, kMsgRspSuid, suidPay, w.pos, true);
        assert(tr.parseSdu(ind.data(), static_cast<uint32_t>(ind.size())));
    }
    assert(tr.alsFound && tr.alsSuid == goodAls && tr.alsSkippedBuggy == 1u && tr.alsSuidTotal == 2u);
    assert(tr.canEnableAls() && tr.clientId == 0x1122334455667788ULL);

    // If ONLY buggy SUID is returned, must NOT select it!
    SscTracker onlyBuggy{};
    {
        PbWriter w{suidPay, 0, sizeof(suidPay), false};
        const char dt[] = "ambient_light";
        w.putBytes(1u, dt, static_cast<uint32_t>(sizeof(dt) - 1u));
        uint8_t ub[24];
        PbWriter wu{ub, 0, sizeof(ub), false};
        wu.putTag(1u, 1u); wu.putFixed64(kBuggyTcs3701Als.lo);
        wu.putTag(2u, 1u); wu.putFixed64(kBuggyTcs3701Als.hi);
        w.putBytes(2u, ub, wu.pos);
        auto ind = buildIndicationQmi(kQmiMsgRepSmall, kSuidLookup, kMsgRspSuid, suidPay, w.pos);
        assert(onlyBuggy.parseSdu(ind.data(), static_cast<uint32_t>(ind.size())));
        assert(!onlyBuggy.alsFound && !onlyBuggy.canEnableAls() && onlyBuggy.alsSkippedBuggy == 1u);
    }

    // 4. Attribute event (msgId=128): name="tcs3701_als", avail=1, stype=0 (STREAMING), rate=2Hz
    {
        uint8_t attrPay[160];
        PbWriter w{attrPay, 0, sizeof(attrPay), false};
        auto addAttr = [&](uint32_t id, auto &&fillData) {
            uint8_t d[48], v[64], a[80];
            PbWriter wd{d, 0, sizeof(d), false};
            fillData(wd);
            PbWriter wv{v, 0, sizeof(v), false};
            wv.putBytes(1u, d, wd.pos);
            PbWriter wa{a, 0, sizeof(a), false};
            wa.putTag(1u, 0u); wa.putVarint(id);
            wa.putBytes(2u, v, wv.pos);
            w.putBytes(1u, a, wa.pos);
        };
        addAttr(0u, [](PbWriter &wd) { const char s[] = "tcs3701_als"; wd.putBytes(2u, s, 11u); });
        addAttr(3u, [](PbWriter &wd) { wd.putTag(5u, 0u); wd.putVarint(1u); });
        addAttr(6u, [](PbWriter &wd) { wd.putTag(3u, 5u); wd.putFixed32(kRate2HzBits); });
        addAttr(16u, [](PbWriter &wd) { wd.putTag(4u, 0u); wd.putVarint(0u); }); // zigzag(0) = 0
        auto ind = buildIndicationQmi(kQmiMsgRepLarge, goodAls, kMsgRspAttr, attrPay, w.pos);
        assert(tr.parseSdu(ind.data(), static_cast<uint32_t>(ind.size())));
        assert(tr.alsAttrGot && strcmp(tr.alsAttr.name, "tcs3701_als") == 0);
        assert(tr.alsAttr.available == 1 && tr.alsAttr.streamType == 0 && tr.alsAttr.rateBits == kRate2HzBits);
    }

    // 5. Measurement events (msgId=1025): both unpacked & packed floats
    {
        uint8_t meas[32];
        PbWriter w{meas, 0, sizeof(meas), false};
        w.putTag(1u, 5u); w.putFixed32(0x437ac000u); // 250.75 lux
        w.putTag(1u, 5u); w.putFixed32(0x44800000u); // 1024.0 raw
        w.putTag(2u, 0u); w.putVarint(3u);           // high accuracy
        auto ind = buildIndicationQmi(kQmiMsgRepSmall, goodAls, kMsgRepMeas, meas, w.pos);
        assert(tr.parseSdu(ind.data(), static_cast<uint32_t>(ind.size())));
        assert(tr.alsMeasCnt == 1u && tr.alsMilliLux == 250750 && tr.alsLux == 250u && tr.alsRaw == 1024u);
        assert(tr.alsStatus == 3u && tr.alsChannelCount == 2u);
    }
    {
        // Packed float array (3 channels)
        uint8_t packed[12];
        gaokun::slpi_qmi::wr32(packed + 0, 0x42c80000u); // 100.0 lux
        gaokun::slpi_qmi::wr32(packed + 4, 0x43fa0000u); // 500.0 raw
        gaokun::slpi_qmi::wr32(packed + 8, 0x41200000u); // 10.0 ch2
        uint8_t meas[32];
        PbWriter w{meas, 0, sizeof(meas), false};
        w.putBytes(1u, packed, sizeof(packed));
        auto ind = buildIndicationQmi(kQmiMsgRepSmall, goodAls, kMsgRepMeas, meas, w.pos);
        assert(tr.parseSdu(ind.data(), static_cast<uint32_t>(ind.size())));
        assert(tr.alsMeasCnt == 2u && tr.alsMilliLux == 100000 && tr.alsLux == 100u && tr.alsRaw == 500u);
        assert(tr.alsChannelCount == 3u && tr.alsChannels[2] == 10000);
    }

    // 6. Error event (msgId=130) & truncated QMI fuzzing safety
    {
        uint8_t errPay[8];
        PbWriter w{errPay, 0, sizeof(errPay), false};
        w.putTag(1u, 0u); w.putVarint(5u);
        auto ind = buildIndicationQmi(kQmiMsgRepSmall, goodAls, kMsgErrEvt, errPay, w.pos);
        assert(tr.parseSdu(ind.data(), static_cast<uint32_t>(ind.size())));
        assert(tr.errEvtCnt == 1u && tr.lastErrCode == 5u);

        // Truncated slices must never crash or OOB under ASan/UBSan
        for (size_t cut = 0; cut < ind.size(); ++cut) {
            (void)tr.parseSdu(ind.data(), static_cast<uint32_t>(cut));
        }
    }
}

} // namespace

int main() {
    testPathNormalization();
    testPackValidationAndVfs();
    testQmiCodecAndTcs3701();
    puts("PASS gaokun_slpi_codec_host (GK3SVFS1 pack, apps_std VFS, QMI 0x190, TCS3701 quirk)");
    return 0;
}
