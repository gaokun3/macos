// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for SC8280XP Video Codec V1 (GaokunVideoBoard.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "../board/gaokun3/native/GaokunVideoFirmware.h"
#include "../board/gaokun3/native/GaokunVideoDma.h"

static_assert(gaokun::video::globalPolicy(0x210406) && gaokun::video::globalPolicy(0x250406) &&
              gaokun::video::globalPolicy(0x2e0406));
static_assert(!gaokun::video::globalPolicy(0x210407) && !gaokun::video::globalPolicy(0x250006) &&
              !gaokun::video::globalPolicy(0x25040e) && !gaokun::video::globalPolicy(0x250400));

static void IOSleep(unsigned) {assert(false);}
#include "../board/gaokun3/native/GaokunMediaRoutes.h"

namespace {

struct FakeBus {
    uint32_t expectedPa = 0;
    uint32_t expectedLen = 0;
    bool allowMap = true;
    bool forbidAccess = false;
    unsigned reads = 0;
    std::vector<std::pair<uint32_t, uint32_t>> regs;

    bool map(uint32_t pa, uint32_t len) {
        assert(!forbidAccess && "prerequisite gate violated: mapped forbidden window");
        if (!allowMap) return false;
        expectedPa = pa;
        expectedLen = len;
        return true;
    }
    uint32_t read(unsigned off) {
        assert(!forbidAccess && "prerequisite gate violated: read forbidden window");
        ++reads;
        for (const auto &kv : regs) {
            if (kv.first == off) return kv.second;
        }
        return 0u;
    }
};

void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = uint8_t(v & 0xffu);
    p[1] = uint8_t((v >> 8) & 0xffu);
}
void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v & 0xffu);
    p[1] = uint8_t((v >> 8) & 0xffu);
    p[2] = uint8_t((v >> 16) & 0xffu);
    p[3] = uint8_t((v >> 24) & 0xffu);
}

std::vector<uint8_t> makeElf32(uint16_t machine, uint32_t loadPaddr, uint32_t loadMemsz, const char *verStr) {
    std::vector<uint8_t> img(4096, 0u);
    img[0] = 0x7fu; img[1] = 'E'; img[2] = 'L'; img[3] = 'F';
    img[4] = 1u; img[5] = 1u; img[6] = 1u;
    wrLe16(&img[16], 2u);       // ET_EXEC
    wrLe16(&img[18], machine);  // EM_XTENSA = 94
    wrLe32(&img[20], 1u);
    wrLe32(&img[24], loadPaddr);
    wrLe32(&img[28], 52u);      // phoff
    wrLe16(&img[40], 52u);
    wrLe16(&img[42], 32u);      // phentsize
    wrLe16(&img[44], 3u);       // phnum: headers + hash + load
    wrLe32(&img[52+16], 52u + 3u * 32u);

    // PH1: hash segment (PT_NULL + QCOM hash flag 2<<24)
    uint8_t *ph0 = &img[84];
    wrLe32(ph0 + 0, 0u);
    wrLe32(ph0 + 4, 256u);
    wrLe32(ph0 + 16, 512u);
    wrLe32(ph0 + 24, 2u << 24);

    // PH2: PT_LOAD
    uint8_t *ph1 = &img[116];
    wrLe32(ph1 + 0, 1u);
    wrLe32(ph1 + 4, 1024u);
    wrLe32(ph1 + 12, loadPaddr);
    wrLe32(ph1 + 16, 1024u);
    wrLe32(ph1 + 20, loadMemsz);
    wrLe32(ph1 + 24, QCOM_MDT_RELOCATABLE | 5u);

    if (verStr) {
        const size_t n = strlen(verStr);
        memcpy(&img[1024], verStr, n);
    }
    return img;
}

void testPrerequisiteGates() {
    using namespace gaokun::video;

    // Case 1: GCC_VIDEO_AHB_CLK halted (bit31=1) -> videocc & iris must NEVER be touched!
    {
        FakeBus gcc, vcc, iris;
        gcc.regs = {{kGccVideoAhbCbcr, kCbcrClkOff}, {kGccVideoAxi0Cbcr, kCbcrClkOff}};
        vcc.forbidAccess = true;
        iris.forbidAccess = true;
        Snapshot s{};
        captureSnapshot(gcc, vcc, iris, s);
        assert(s.gccMapped && !s.videoccRead && !s.irisRead);
        assert(vcc.reads == 0 && iris.reads == 0);
    }

    // Case 2: GCC AHB running, MVS0C GDSC off -> videocc read, iris must NEVER be touched!
    {
        FakeBus gcc, vcc, iris;
        gcc.regs = {{kGccVideoAhbCbcr, kCbcrEnable}, {kGccVideoAxi0Cbcr, kCbcrEnable},
                    {kGccVideoXoCbcr, kCbcrEnable}};
        vcc.regs = {
            {kVccMvs0cGdscr, kGdscSwCollapse},
            {kVccMvs0cCbcr, kCbcrClkOff},
            {kVccAhbCbcr, kCbcrEnable},
        };
        iris.forbidAccess = true;
        Snapshot s{};
        captureSnapshot(gcc, vcc, iris, s);
        assert(s.gccMapped && s.videoccRead && !s.irisRead);
        assert(vcc.reads > 0 && iris.reads == 0);
    }

    // Case 3: All prerequisites on -> iris HW_VERSION / INTR / SCIACMDARG0 read cleanly.
    {
        FakeBus gcc, vcc, iris;
        gcc.regs = {{kGccVideoAhbCbcr, kCbcrEnable}, {kGccVideoAxi0Cbcr, kCbcrEnable}, {kGccVideoXoCbcr, kCbcrEnable}};
        vcc.regs = {
            {kVccPll0Base + kVccPllModeOff, 0x80000005u},
            {kVccPll0Base + kVccPllLValOff, 0x25u},
            {kVccMvs0cGdscr, kGdscPwrOn},
            {kVccMvs0cCbcr, kCbcrEnable},
            {kVccMvs0Gdscr, kGdscPwrOn},
            {kVccMvs0Cbcr, kCbcrEnable},
            {kVccAhbCbcr, kCbcrEnable},
            {kVccXoCbcr, kCbcrEnable},
        };
        iris.regs = {
            {kIrisRegHwVersion, 0x06000000u},
            {kIrisRegIntrStatus, 0x0u},
            {kIrisRegSciacmdArg0, 0x1u},
            {kIrisRegCorePwrStat, 0x1u},
        };
        Snapshot s{};
        captureSnapshot(gcc, vcc, iris, s);
        assert(s.gccMapped && s.videoccRead && s.irisRead);
        assert(s.irisHwVersion == 0x06000000u);
        assert(s.irisSciacmdArg0 == 0x1u);
        // Live SC8280XP readback. Zero CBCRs are never enough on their own.
        vcc.regs = {{kVccMvs0cGdscr, 0xf8282800}, {kVccMvs0cCbcr, 0x221},
                    {kVccMvs0Gdscr, 0xf8282800}, {kVccMvs0Cbcr, 0x221},
                    {kVccAhbCbcr, 0}, {kVccXoCbcr, 0},
                    {kVccPll0Base, 0x80801805}, {kVccPll0Base+kVccPllLValOff, 0x25},
                    {kVccMvs0CmdRcgr, 0}};
        iris.forbidAccess = true;
        captureSnapshot(gcc, vcc, iris, s);
        assert(!s.irisRead);
        for (auto &reg : vcc.regs) {
            const auto saved = reg.second;
            reg.second = UINT32_MAX;
            captureSnapshot(gcc, vcc, iris, s, true);
            assert(!s.irisRead);
            reg.second = saved;
        }
        iris.forbidAccess = false;
        for (uint32_t validL : {0x25u, 0x34u, 0x39u, 0x45u}) {
            vcc.regs[7].second = validL;
            captureSnapshot(gcc, vcc, iris, s, true);
            assert(s.irisRead);
        }
        for (uint32_t badL : {0x00u, 0x53u, 0x57u, UINT32_MAX}) {
            vcc.regs[7].second = badL;
            captureSnapshot(gcc, vcc, iris, s, true);
            assert(!s.irisRead);
        }
        vcc.regs[7].second = 0x25u;
        captureSnapshot(gcc, vcc, iris, s, true);
        assert(s.irisRead);
        iris.regs[0].second = 0;
        captureSnapshot(gcc, vcc, iris, s, true);
        assert(s.irisMapped && !s.irisRead);
        iris.forbidAccess = true;
        gcc.regs[1].second |= kCbcrAres;
        captureSnapshot(gcc, vcc, iris, s);
        assert(s.videoccRead && !s.irisRead);
        gcc.regs[2].second = kCbcrClkOff;
        vcc.forbidAccess = true;
        captureSnapshot(gcc, vcc, iris, s);
        assert(!s.videoccRead && !s.irisRead);
    }
}

void testSmmuAudit() {
    using namespace gaokun::video;
    FakeBus smmu;
    smmu.regs = {
        {0x000u, 0x00000406u},
        {0x020u, 0x7c017ed4u},
        {0x024u, 0x6000007fu},
        {0x028u, 0x00005111u},
        {0x048u, 0x00000000u},
        // SMR 10: valid entry matching 0x2a00 mask 0x400 (covers 0x2a00 & 0x2e00) -> bypass
        {0x800u + 4u * 10u, (1u << 31) | (0x0400u << 16) | 0x2a00u},
        {0xc00u + 4u * 10u, (1u << 16)}, // BYPASS
        // SMR 11: valid entry matching unrelated SID 0x1000
        {0x800u + 4u * 11u, (1u << 31) | 0x1000u},
        {0xc00u + 4u * 11u, 0x00000005u},
    };
    SmmuAudit a{};
    auditSmmu(smmu, a);
    assert(a.ok && a.layoutOk);
    assert(a.freeSmrs == kSmmuGroups - 2u);
    assert(a.dma.hits == 0x3u);
    assert(a.dma.s2cr == (1u << 16));
    assert(a.fw.hits == 0x0u);

    {
        FakeBus q=smmu;
        q.regs.resize(5);
        q.regs.push_back({0x800+4*10,0x80002a00u});
        q.regs.push_back({0xc00+4*10,kVideoBank});
        q.regs.push_back({0x800+4*11,0x80002e00u});
        q.regs.push_back({0xc00+4*11,kVideoBank});
        StreamSurvey audio{0xc01,103};
        auditSmmu(q,a,&audio);
        assert(!a.ok && !audio.complete);
        auditSmmu(q,a,&audio,{10,11});
        assert(a.ok && audio.complete && !audio.matches && a.videoUsed && a.dma.hits==3);
        // A client may only discount the exact CP pair that the media
        // lease owns along with both ordinary video streams.
        FakeBus live=q;
        live.regs.push_back({0x800+4*12,0x80002a04u});
        live.regs.push_back({0xc00+4*12,kArpBank});
        live.regs.push_back({0x800+4*13,0x80002e04u});
        live.regs.push_back({0xc00+4*13,kArpBank});
        for (const auto bad:{IrisSlots{10,11},IrisSlots{10,11,13,12},
                             IrisSlots{10,11,12,12},IrisSlots{10,11,12,14}}) {
            auditSmmu(live,a,&audio,bad);
            assert(!a.ok && !audio.complete);
        }
        auditSmmu(live,a,&audio,{10,11,12,13});
        assert(a.ok && a.arp.hits==3 && a.arpUsed && audio.complete && !audio.matches);
        StreamSurvey sensor{0x521,104};
        auditSmmu(live,a,&sensor,{10,11,12,13});
        assert(a.ok && sensor.complete && !sensor.matches);
        // CB15 may lose zero, one or both aliases before its final
        // reset fails. CB101 may be pinned independently on the same exit.
        for (unsigned mask=0;mask<16;mask++) {
            auto broken=live;
            gaokun::MediaRoutes routes{};
            gaokun::MediaLease lease(routes);
            lease.claimPersistent(1); // concurrent SLPI
            const auto setup=lease.video(10,11,[&]{
                gaokun::MediaLease cp(routes);
                cp.claimPersistent(2);
                routes.arpFirst=12;routes.arpSecond=13;
                auditSmmu(broken,a,&sensor,mediaSlots(cp));
                assert(a.ok && sensor.complete && cp.capacity(a.freeSmrs)==kSmmuGroups+1);
                for (unsigned j=0;j<4;j++) {
                    if (!(mask&(1u<<j))) broken.regs[5+2*j].second=0;
                    else if (j&1) broken.regs[6+2*j].second=kFault;
                }
                retainIrisSlots<kArpBank>(cp,broken,12,13,true);
                return -1;
            });
            assert(setup==-1);
            retainIrisSlots<kVideoBank>(lease,broken,10,11,false);
            assert(routes.owned==1u+__builtin_popcount(mask));
            for (StreamSurvey *observer:{&audio,&sensor}) {
                auditSmmu(broken,a,observer,mediaSlots(lease));
                assert(a.ok && observer->complete && lease.capacity(a.freeSmrs)==kSmmuGroups+1);
            }
            if (mask) {
                unsigned j=__builtin_ctz(mask);
                const auto route=broken.regs[6+2*j].second;
                broken.regs[6+2*j].second=104;
                auditSmmu(broken,a,&sensor,mediaSlots(lease));
                assert(!a.ok && !sensor.complete);
                broken.regs[6+2*j].second=route;
                broken.regs[5+2*j].second|=0x04000000u;
                auditSmmu(broken,a,&audio,mediaSlots(lease));
                assert(!a.ok && !audio.complete);
            }
        }
        // An attach that failed before the persistent claim still owns
        // exactly the aliases that remained valid on the bus.
        {
            gaokun::MediaRoutes routes{};
            gaokun::MediaLease lease(routes);
            retainIrisSlots<kArpBank>(lease,live,12,13,false);
            assert(routes.owned==2 && routes.arpRetained);
            auto cpOnly=live;
            cpOnly.regs[5].second=cpOnly.regs[7].second=0;
            auditSmmu(cpOnly,a,&audio,mediaSlots(lease));
            assert(a.ok && a.arpUsed && audio.complete);
            auditSmmu(cpOnly,a,&audio,{~0u,~0u,12,13});
            assert(!a.ok && !audio.complete);
        }
        live.regs.back().second=104;
        auditSmmu(live,a,&sensor,{10,11,12,13});
        assert(!a.ok && !sensor.complete);
        live.regs.back().second=kArpBank;
        live.regs[9].second|=0x04000000u;
        auditSmmu(live,a,&sensor,{10,11,12,13});
        assert(!a.ok && !sensor.complete);
        for (const auto wrong : {IrisSlots{11,10},IrisSlots{10,12}}) {
            auditSmmu(q,a,&audio,wrong);
            assert(!a.ok);
        }
        q.regs.back().second=103;
        auditSmmu(q,a,&audio,{10,11});
        assert(!a.ok);
        q.regs.back().second=kVideoBank;
        q.regs[5].second|=0x04000000;
        auditSmmu(q,a,&audio,{10,11});
        assert(!a.ok);
        q.regs[5].second=0x80002a00u;
        q.regs.pop_back();q.regs.pop_back();
        auditSmmu(q,a,&audio,{10,11});
        assert(!a.ok);
    }
    // A mask covering another SID and an indirect S2 user are both
    // visible. A duplicate match is retained as ambiguity, never "free".
    {
        FakeBus q=smmu;
        StreamSurvey first{0x0c01,103};
        auditSmmu(q,a,&first);
        assert(first.complete && !first.matches && !first.nested && !first.users);
        q.regs.push_back({0x800+16*4,0x80010c00});
        q.regs.push_back({0xc00+16*4,103});
        q.regs.push_back({0x1000+4*12,(3u<<16)|(103u<<8)});
        q.regs.push_back({0x1000+4*103,0x1f300});
        q.regs.push_back({0x1800+4*103,1});
        StreamSurvey next{0x0c01,103};
        auditSmmu(q,a,&next);
        assert(next.complete && next.matches==1 && next.index==16 && next.route==103);
        assert(next.users==1 && next.nested==1 && next.attr==0x1f300 && next.attr2==1);
        assert(!first.same(next));
        auditSmmu(q,a,&first);
        assert(first.same(next));
        q.regs.push_back({0x800+17*4,0x80000c01});
        q.regs.push_back({0xc00+17*4,0x10000});
        auditSmmu(q,a,&next);
        assert(next.matches==2 && next.users==1 && !first.same(next));
        q.regs[4].second=0x2;
        auditSmmu(q,a,&next);
        assert(!next.complete && !first.same(next));
        StreamSurvey invalid{0x0c01,kSmmuBanks};
        q.forbidAccess=true;
        auditSmmu(q,a,&invalid);
        assert(!invalid.complete && !a.ok);
        auditSmmu(smmu,a);
    }

    char buf[kStatusBytes] = {};
    Snapshot s{};
    int n = formatStatus(s, a, 1u, buf, sizeof(buf));
    assert(n > 0 && strstr(buf, "GK3VID st=1") != nullptr);
    assert(strstr(buf, "dma=3(10000)") != nullptr);
    assert(!formatStatus(s, a, 1u, buf, 64) && !buf[0]);
    smmu.regs.push_back({0x800u+4u*12u, (1u<<31) | 0x2a00u});
    smmu.regs.push_back({0xc00u+4u*12u, 1});
    auditSmmu(smmu, a);
    assert(!a.ok && a.ambiguous);
    smmu.regs.resize(smmu.regs.size() - 2);
    smmu.regs.push_back({0x800u+4u*15u, (1u<<31) | (0x400u << 16) | kSmmuSidArp});
    smmu.regs.push_back({0xc00u+4u*15u, kArpBank});
    smmu.regs.push_back({0x1000u+4u*47u, (3u<<16) | (kVideoBank<<8)});
    auditSmmu(smmu, a);
    assert(a.ok && a.videoUsed && a.arpUsed && a.arp.hits == 3 && a.arp.index == 15);
    smmu.regs[4].second = 0x2;
    auditSmmu(smmu, a);
    assert(!a.ok && a.gfsr == 2);
}

void testElfValidator() {
    using namespace gaokun::video;
    QcomMdtImage image{};
    // Valid Gen1 Xtensa firmware matching qcvss8280.mbn
    auto gen1 = makeElf32(94u, 0x86700000u, 0x200000u, "QC_IMAGE_VERSION_STRING=video-firmware.1.1-test");
    auto r1 = validateElf32(gen1.data(), gen1.size(), image);
    assert(r1.valid && !r1.isGen2 && r1.loadSegs == 1u && r1.memSpan == 0x200000u);
    assert(r1.metaSize == 52u + 96u + 512u);

    // Valid Gen2 detection
    auto gen2 = makeElf32(94u, 0x86700000u, 0x200000u, "QC_IMAGE_VERSION_STRING=video-firmware.2.0-test");
    auto r2 = validateElf32(gen2.data(), gen2.size(), image);
    assert(r2.valid && r2.isGen2);

    // Wrong arch (ARM instead of Xtensa) rejected
    auto badArch = makeElf32(40u, 0x86700000u, 0x200000u, nullptr);
    assert(!validateElf32(badArch.data(), badArch.size(), image).valid);

    // Oversized > 5 MiB pil_video_mem rejected
    auto big = makeElf32(94u, 0x86700000u, 0x600000u, nullptr);
    assert(!validateElf32(big.data(), big.size(), image).valid);
    for (size_t len=0; len<2048; ++len)
        assert(!validateElf32(gen1.data(), len, image).valid);
    wrLe32(&gen1[24], 0x86705000);
    assert(!validateElf32(gen1.data(), gen1.size(), image).valid);
}

void testFirmware(const char *path) {
    using namespace gaokun::video;
    FILE *file = fopen(path,"rb");
    assert(file && !fseek(file,0,SEEK_END));
    const long len = ftell(file);
    assert(len>0 && len<8*1024*1024);
    rewind(file);
    std::vector<uint8_t> buf(len);
    assert(fread(buf.data(),1,len,file)==size_t(len));
    fclose(file);
    QcomMdtImage image{};
    auto fw = validateElf32(buf.data(),buf.size(),image);
    assert(fw.valid && !fw.isGen2 && fw.memSpan == kFwRegionSize && fw.loadSegs == 14);
    FirmwareView view{buf.data(),buf.size()};
    std::vector<uint8_t> meta(fw.metaSize);
    assert(qcom_mdt_metadata(&image,FirmwareView::read,&view,meta.data(),meta.size()) == 0);
    assert(!memcmp(meta.data(),buf.data(),image.header_size));
    const auto &hash = image.segment[image.hash];
    assert(!memcmp(meta.data()+image.header_size,buf.data()+hash.file_offset,hash.file_size));
    // Make two loads overlap, then make the hash segment leave the file.
    wrLe32(buf.data()+52+3*32+12,fw.minAddr);
    assert(!validateElf32(buf.data(),buf.size(),image).valid);
    wrLe32(buf.data()+52+32+4,UINT32_MAX);
    assert(!validateElf32(buf.data(),buf.size(),image).valid);
    printf("PASS Gen1 MDT header+hash=%u span=%u loads=%u\n",fw.metaSize,fw.memSpan,fw.loadSegs);
}

} // namespace

int main(int argc, char **argv) {
    testPrerequisiteGates();
    struct Slot { unsigned slot; } slots[2]{};
    for (unsigned b : {0x800u,0xc00u}) {
        assert(!gaokun::video::ownsDmaSlot(slots,0,b));
        slots[0].slot = 9;
        assert(!gaokun::video::ownsDmaSlot(slots,1,b));
        assert(gaokun::video::ownsDmaSlot(slots,1,b+36));
        assert(!gaokun::video::ownsDmaSlot(slots,1,b+37));
        assert(gaokun::video::ownsDmaSlot(slots,2,b));
        assert(!gaokun::video::ownsDmaSlot(slots,3,b));
        slots[0].slot = 0;
    }
    testSmmuAudit();
    testElfValidator();
    for (int i=1; i<argc; ++i) testFirmware(argv[i]);
    printf("PASS: video_v1_host (gates, smmu audit, elf32 xtensa validator, telemetry)\n");
    return 0;
}
