// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>

namespace GaokunNvme {
// SC8280XP PCIe2A, Huawei Gaokun3.
constexpr uint32_t kDbi = 0x3c000000, kCfg = 0x3c100000;
constexpr uint32_t kMem = 0x3c300000, kEnd = 0x3e000000;
constexpr uint32_t kOn = 1U << 31;

namespace Log {
constexpr uint64_t esp = 732555264, espSize = 2097152;
constexpr unsigned cluster = 172780, clusters = 1024, records = clusters - 1;
constexpr uint64_t file = esp + 4128 + (cluster - 2) * 8ULL;
static_assert(cluster > 2 && file + clusters * 8 <= esp + espSize);
}
struct Partition {
    uint64_t start, blocks;
    unsigned index;
    const char *signature;
};
constexpr unsigned kMaxParts = 32;
struct Report {
    uint32_t power, halted, pins, link, debug, windows, id, classCode, bar, mapped;
    uint32_t capLo, capHi, version, cc, csts;
    uint32_t temporary, types, firstBase, firstLimit, firstTarget;
    uint32_t command, aqa, sidCfg, sidOffset, sidEntry;
    uint64_t asq, acq;
    const char *admin;
    bool identify;
    uint32_t cid, completion, namespaces, nsid, sector, finalStatus, commandStatus;
    uint64_t blocks;
    uint64_t dma[16];

    bool fast, enableIo, rwRequested, writeEnable, logRequested, logQueues, logEsp;
#if GK3_SHARED_APFS
    // Set only after the journal, both FATs and the GPT were verified.
    bool espWritable;
    uint32_t logDirOffset, logTail[2], rootEnd[2];
    uint8_t espBoot[512];
#endif
    unsigned systemMask;
    uint32_t rwMatches, writeSlot;
    uint64_t writeStart, writeBlocks, lastLba, lastWriteLba;
    uint32_t ioSeq, reads, writes, flushes, partitions;
    bool protective, headerOk, arrayOk;
    Partition parts[kMaxParts];
    const char *(*diagnose)(Report &, uint32_t *);
    const char *(*serve)(Report &, uint32_t *);
    char model[41];
};

// Validate the entire logical request before mapping any part of it.
inline bool mapRead(uint64_t base, uint64_t capacity, uint64_t block, uint64_t count, uint64_t &lba) {
    if (!count || block >= capacity || count > capacity - block || capacity > UINT64_MAX - base)
        return false;
    lba = base + block;
    return true;
}

#if GK3_SHARED_APFS
constexpr unsigned kDataSlot=6;
constexpr uint64_t kDataLba=734652416, kDataSectors=265562112;
static_assert(kDataLba+kDataSectors == ((1000215216ULL-33)/2048)*2048);
constexpr bool dataSizeAllowed(uint64_t sectors) { return sectors==kDataSectors; }
bool sharedMutable(uint64_t lba,uint64_t count);
static_assert(Log::esp+Log::espSize == kDataLba);
inline bool espRange(const Report &r,uint64_t lba,uint64_t count) {
    using namespace Log;
    if (!r.espWritable || !r.logEsp || !r.logRequested || !r.logQueues ||
        !r.fast || !r.nsid || !count || lba<esp || lba>=kDataLba || count>kDataLba-lba)
        return false;
    return lba+count<=file || lba>=file+clusters*8ULL;
}
// Check the final DMA copy. FSKit may coalesce ordinary FAT updates with
// protected entries in the same sector. Permit unchanged links in either FAT.
inline bool espPayload(const Report &r,uint64_t lba,unsigned count,const uint8_t *data) {
    using namespace Log;
    if (!data || !espRange(r,lba,count) || r.logDirOffset>=4096 || r.logDirOffset%32)
        return false;
    const auto get=[](const uint8_t *p) {
        uint32_t v;
        memcpy(&v,p,sizeof(v));
        return v;
    };
    for (unsigned i=0;i<count;++i,data+=512) {
        const uint64_t off=lba-esp+i;
        if (off>=4128+8) continue;
        if (off<32) {
            // BPB pins geometry. Permit free-count/hint writes to FSInfo.
            if ((off==0 || off==6) && memcmp(data,r.espBoot,512)) return false;
        } else if (off<4128) {
            const unsigned fat=(off-32)/2048, first=((off-32)%2048)*128;
            if (!first && get(data+8)!=r.rootEnd[fat]) return false;
            if (first>=cluster+clusters || first+128<=cluster) continue;
            for (unsigned c=first;c<first+128;++c) {
                if (c<cluster || c>=cluster+clusters) continue;
                if (get(data+4*(c-first))!=(c+1==cluster+clusters?r.logTail[fat]:c+1))
                    return false;
            }
        } else {
            const unsigned base=(off-4128)*512;
            for (unsigned j=0;j<512;j+=32) {
                const uint8_t *e=data+j;
                if (base+j<r.logDirOffset && !*e) return false;
                const bool isLog=!memcmp(e,"GK3LOG  BIN",11);
                if (isLog!=(base+j==r.logDirOffset)) return false;
                if (isLog && (e[11]!=32 || (get(e+20)&65535)!=(cluster>>16) ||
                    (get(e+26)&65535)!=(cluster&65535) || get(e+28)!=clusters*4096))
                    return false;
            }
        }
    }
    return true;
}
#else
constexpr unsigned kDataSlot=9;
// p9 retains its original start and identity. The second layout reclaims
// xnulinux-root through the last whole MiB before the backup GPT.
constexpr uint64_t kDataLba=777119744, kDataSectors=67108864;
constexpr uint64_t kExpandedDataSectors=223094784;
static_assert(kDataLba+kExpandedDataSectors == ((1000215216ULL-33)/2048)*2048);
constexpr bool dataSizeAllowed(uint64_t sectors) {
    return sectors==kDataSectors || sectors==kExpandedDataSectors;
}
#endif
inline bool writeAllowed(const Report &r,uint64_t lba,uint64_t count) {
    if (!r.writeEnable || !r.rwRequested || !count || !r.headerOk || !r.arrayOk ||
        !r.protective || r.sector!=512 || r.rwMatches!=1 || r.writeSlot!=kDataSlot ||
        r.writeStart!=kDataLba || !dataSizeAllowed(r.writeBlocks) ||
        r.blocks<kDataLba+r.writeBlocks) return false;
#if GK3_SHARED_APFS
    if (lba<kDataLba) return espRange(r,lba,count);
#endif
    return lba>=kDataLba && count<=r.writeBlocks && lba-kDataLba<=r.writeBlocks-count
#if GK3_SHARED_APFS
        && sharedMutable(lba,count)
#endif
        ;
}
inline const char *queueLayout(const Report &r) {
    const unsigned mps = (r.cc >> 7) & 15U;
    if (mps < ((r.capHi >> 16) & 15U) || mps > ((r.capHi >> 20) & 15U)) return "page";
    const uint64_t mask = (4096ULL << mps) - 1;
    const unsigned sq = 1 + (r.aqa & 4095U), cq = 1 + ((r.aqa >> 16) & 4095U);
    if (!r.asq || !r.acq || sq < 2 || cq < 2 || (r.aqa & 0xf000f000U)) return "invalid";
    if ((r.asq | r.acq) & mask) return "align";
    if (r.asq > UINT64_MAX - sq * 64U || r.acq > UINT64_MAX - cq * 16U) return "overflow";
    if (r.asq < r.acq + cq * 16U && r.acq < r.asq + sq * 64U) return "overlap";
    return "configured";
}

template <typename Bus>
void readRouting(Bus &bus, Report &r) {
    r.sidCfg = UINT32_MAX;
    if (!bus.map(0x01c20000, 0x3000)) return;
    r.sidCfg = bus.read(0x2c00);
    r.sidOffset = bus.read(0x234);
    if (r.sidCfg & 1U) return;
    for (unsigned i = 0; i < 256; ++i) {
        const uint32_t entry = bus.read(0x2000 + 4 * i);
        if ((entry >> 16) == 0x0100U) {
            r.sidEntry = entry;
            break;
        }
    }
}

struct Region {
    uint32_t type, base, limit;
    uint64_t target;
};

// Pages 0..4: admin SQ/CQ, 4K scratch/Identify/write-DMA, IO SQ1, IO CQ1.
// Pages 5..12: 32 KiB physically-discontiguous batch DMA pages.
inline unsigned pageCount(const Report &r) {
    return r.fast ? (r.logRequested ? 16 : 13) : (r.enableIo ? 5 : 3);
}

inline bool validDma(const Report &r) {
    for (unsigned i = 0; i < pageCount(r); ++i) {
        const uint64_t pa = r.dma[i];
        if (pa < 0x80000000ULL || pa >= (1ULL << 36) || (pa & 4095U) ||
            pa == r.asq || pa == r.acq) return false;
        for (unsigned j = 0; j < i; ++j)
            if (r.dma[j] == pa) return false;
    }
    return true;
}

template <typename Bus>
struct Queue {
    Bus &bus;
    Report &r;
    uint32_t *pages;

    const char *submit(bool io, unsigned index, unsigned opcode, uint64_t ptr,
                       uint32_t cdw10, uint32_t cdw11, unsigned nlb = 0, uint64_t prp2 = 0) {
        if (io && opcode != 2) {
            const uint64_t lba = cdw10 | (uint64_t(cdw11) << 32);
            const unsigned sectors = (nlb & 0xffffU) + 1U;
            const bool isFlush = opcode == 0 && !ptr && !prp2 && !lba && !nlb && r.writeEnable;
            const bool isWrite = opcode == 1 && !(nlb & ~0xffffu) &&
                                 ((sectors<=8 && ptr==r.dma[2] && !prp2) ||
                                  (sectors>8 && sectors<=16 && r.fast && ptr==r.dma[5] && prp2==r.dma[6])) &&
                                 writeAllowed(r, lba, sectors);
            if (!isFlush && !isWrite) return "read-only";
#if GK3_SHARED_APFS
            if (isWrite && lba<kDataLba && !espPayload(r,lba,sectors,
                    reinterpret_cast<const uint8_t *>(pages+(sectors>8?5:2)*1024)))
                return "read-only";
#endif
        }
        auto *data = pages + 2048;
        const unsigned slot = index & 15U, next = (index + 1) & 15U;
        uint32_t *sq = pages + (io ? 3072 : 0) + slot * 16;
        uint32_t *cqBase = pages + (io ? 4096 : 1024);
        volatile uint32_t *cq = cqBase + slot * 4;
        r.cid = (index + 1) & 0xffffU;
        r.completion = 0;
        memset(sq, 0, 64);
        sq[0] = (r.cid << 16) | opcode;
        sq[1] = io ? r.nsid : 0;
        sq[6] = uint32_t(ptr);
        sq[7] = uint32_t(ptr >> 32);
        sq[8] = uint32_t(prp2);
        sq[9] = uint32_t(prp2 >> 32);
        sq[10] = cdw10;
        sq[11] = cdw11;
        sq[12] = nlb;
        if (io && opcode == 2) {
            memset(data, 0, 4096);
            bus.sync(data, 4096);
        }
        bus.sync(sq, 64);
        bus.write(io ? 0x1008 : 0x1000, next);
        for (unsigned i = 0; i < 3000; ++i) {
            bus.sync(cqBase + (slot & ~3U) * 4, 64);
            const uint32_t status = cq[3];
            if (((status >> 16) & 1U) == (1U ^ ((index >> 4) & 1U))) {
                r.completion = status;
                if ((status & 0xffffU) != r.cid || (cq[2] >> 16) != unsigned(io)) return "bad-cqe";
                bus.write(io ? 0x100c : 0x1004, next);
                if ((status >> 17) & 0x7ffU)
                    return !io ? "queue-error" : opcode == 2 ? "read-error" : opcode == 1 ? "write-error" : "flush-error";
                if (io && opcode == 2) bus.sync(data, 4096);
                return nullptr;
            }
            if (io && r.fast && i < 32) bus.spin();
            else bus.pause();
        }
        return io ? (opcode == 1 ? "write-timeout" : opcode == 0 ? "flush-timeout" : "read-timeout")
                  : "queue-timeout";
    }

    // Pages 5..12 are contiguous in kernel VA only. Each PRP names a physical page.
    const char *batchRead(uint64_t lba, unsigned count) {
        if (!r.fast || !r.sector || 4096 % r.sector || !count || count > 32768 / r.sector ||
            lba >= r.blocks || count > r.blocks - lba) return "bounds";
        r.lastLba = lba;
        const unsigned limit = 8192 / r.sector;
        const unsigned depth = (count + limit - 1) / limit;
        const unsigned bytes = (count * r.sector + 4095) & ~4095U;
        auto *data = pages + 5120;
        memset(data, 0, bytes);
        bus.sync(data, bytes);
        for (unsigned j = 0; j < depth; ++j) {
            const unsigned n = count < limit ? count : limit;
            auto *sq = pages + 3072 + ((r.ioSeq + j) & 15U) * 16;
            memset(sq, 0, 64);
            sq[0] = ((r.ioSeq + j + 1U) << 16) | 2U;
            sq[1] = r.nsid;
            const auto *prp = r.dma + 5 + j * 2;
            sq[6] = uint32_t(prp[0]);
            sq[7] = uint32_t(prp[0] >> 32);
            if (n * r.sector > 4096) {
                sq[8] = uint32_t(prp[1]);
                sq[9] = uint32_t(prp[1] >> 32);
            }
            sq[10] = uint32_t(lba);
            sq[11] = uint32_t(lba >> 32);
            sq[12] = n - 1;
            bus.sync(sq, 64);
            lba += n;
            count -= n;
        }
        bus.write(0x1008, (r.ioSeq + depth) & 15U);
        unsigned seen = 0;
        for (unsigned j = 0; j < depth; ++j) {
            const unsigned index = r.ioSeq + j;
            auto *cq = pages + 4096 + (index & 15U) * 4;
            for (unsigned i = 0; ; ++i) {
                bus.sync(pages + 4096 + (index & 12U) * 4, 64);
                const uint32_t status = static_cast<volatile uint32_t *>(cq)[3];
                if (((status >> 16) & 1U) == (1U ^ ((index >> 4) & 1U))) {
                    r.completion = status;
                    r.cid = status & 0xffffU;
                    const unsigned id = uint16_t(r.cid - r.ioSeq - 1U);
                    if ((cq[2] >> 16) != 1 || id >= depth || (seen & (1U << id))) return "bad-cqe";
                    if ((status >> 17) & 0x7ffU) return "read-error";
                    seen |= 1U << id;
                    break;
                }
                if (i >= 3000) return "read-timeout";
                if (i < 32) bus.spin();
                else bus.pause();
            }
        }
        r.ioSeq += depth;
        r.reads += depth;
        bus.write(0x100c, r.ioSeq & 15U);
        bus.sync(data, bytes);
        return nullptr;
    }

    const char *read(uint64_t lba, unsigned count = 1) {
        if (!r.sector || !count || count > 4096 / r.sector ||
            lba >= r.blocks || count > r.blocks - lba) return "bounds";
        r.lastLba = lba;
        const char *failure = submit(true, r.ioSeq, 2, r.dma[2], uint32_t(lba), uint32_t(lba >> 32), count - 1);
        if (!failure) { ++r.ioSeq; ++r.reads; }
        return failure;
    }

    const char *write(uint64_t lba,unsigned count,const void *src) {
        if (!src || !writeAllowed(r,lba,count) || count>(r.fast ? 16u : 8u)) return "read-only";
        const unsigned i=count>8 ? 5 : 2;
        auto *dst=pages+i*1024;
        memcpy(dst,src,count*512);
        bus.sync(dst,count*512);
        r.lastWriteLba=lba;
        if(auto e=submit(true,r.ioSeq,1,r.dma[i],uint32_t(lba),uint32_t(lba>>32),
                         count-1,count>8?r.dma[6]:0)) return e;
        ++r.ioSeq; ++r.writes;
        return nullptr;
    }
    const char *flush() {
        if (!r.writeEnable) return "read-only";
        if (auto e=submit(true,r.ioSeq,0,0,0,0)) return e;
        ++r.ioSeq; ++r.flushes;
        return nullptr;
    }
};
template <typename Bus>
const char *createIoQueues(Bus &bus, Report &r, uint32_t *pages) {
    if (r.sector != 512 || r.blocks != 1000215216 || (r.capHi & 15U)) return "io-format";
    Queue<Bus> q{bus, r, pages};
    const bool two = r.logRequested && r.fast;
    const char *err = q.submit(false,3,9,0,7,two ? 0x10001U : 0);
    if(err) return err;
    uint32_t granted=pages[1024+12];
    r.logQueues=two && (granted & 0xffffU) && (granted >> 16);
    if (!err) err = q.submit(false, 4, 5, r.dma[4], 0x000f0001, 1);
    if (!err) err = q.submit(false, 5, 1, r.dma[3], 0x000f0001, 0x00010001);
    if (!err && r.logQueues) {
        err=q.submit(false,6,5,r.dma[14],0x000f0002,1);
        if (!err) err=q.submit(false,7,1,r.dma[13],0x000f0002,0x00020001);
    }
    if (!err) r.ioSeq=0;
    return err;
}

template <typename Bus>
const char *startIo(Bus &bus, Report &r, uint32_t *pages) {
    if (auto error = createIoQueues(bus, r, pages)) return error;
    if (r.diagnose) return r.diagnose(r, pages);
    return r.serve ? r.serve(r, pages) : "no-consumer";
}

// The DMA pages remain pinned until the controller is quiescent.
template <typename Bus>
const char *identify(Bus &bus, Report &r, uint32_t *pages, const char *(*prepareDma)(Report &)) {
    auto waitStatus = [&](uint32_t mask, uint32_t value, unsigned timeout) {
        for (unsigned ms = 0; ms < timeout; ++ms) {
            r.finalStatus=bus.read(0x1c);
            if (r.finalStatus == UINT32_MAX || (r.finalStatus & 2)) return false;
            if ((r.finalStatus & mask) == value) return true;
            bus.pause();
        }
        return false;
    };
    if (!pages || !validDma(r)) return "dma-addr";
    if (bus.read(0x14) != r.cc || bus.read(0x1c) != r.csts) return "unstable";
    const unsigned timeout = 500U * (1U + (r.capLo >> 24));
    // Quiesce the boot controller if currently active before replacing its queues.
    if ((r.cc & 1U) || (r.csts & 1U)) {
        bus.write(0x14, r.cc | (1U << 14));
        if (!waitStatus(12, 8, 5000)) return "fw-shutdown";
        bus.write(0x14, 0);
        if (!waitStatus(1, 0, timeout)) return "fw-disable";
    }
    const unsigned bytesToClear = pageCount(r) * 4096;
    memset(pages, 0, bytesToClear);
    bus.sync(pages, bytesToClear);
    // Never switch the DMA domain while firmware's queues are in use.
    if (prepareDma) {
        if (const char *err = prepareDma(r)) return err;
    }
    bus.write(0x24, 0x000f000f);
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned off = 0x28 + 8 * i;
        bus.write(off, uint32_t(r.dma[i]));
        bus.write(off + 4, uint32_t(r.dma[i] >> 32));
        if ((bus.read(off) | (uint64_t(bus.read(off + 4)) << 32)) != r.dma[i])
            return "queue-readback";
    }
    if (bus.read(0x24) != 0x000f000f) return "queue-readback";
    bus.write(0x14, 0x00460001);
    const char *result = "enable";
    if (waitStatus(1, 1, timeout)) {
        bus.write(0x0c, UINT32_MAX); // Poll completions, no admin interrupts.
        for (unsigned n = 0; n < 3; ++n) {
            r.cid = n + 1;
            uint32_t *sq = pages + 16 * n;
            volatile uint32_t *cq = pages + 1024 + 4 * n;
            uint32_t *data = pages + 2048;
            memset(data, 0, 4096);
            sq[0] = (r.cid << 16) | 6U;
            sq[1] = n == 2 ? r.nsid : 0;
            sq[6] = uint32_t(r.dma[2]);
            sq[7] = uint32_t(r.dma[2] >> 32);
            sq[10] = n == 0 ? 1 : n == 1 ? 2 : 0; // controller, active list, namespace
            bus.sync(data, 4096);
            bus.sync(sq, 64);
            bus.write(0x1000, n + 1);
            for (unsigned i = 0; i < 3000; ++i) {
                bus.sync(pages + 1024, 64);
                r.completion = cq[3];
                if (r.completion & 0x10000U) break;
                bus.pause();
            }
            r.commandStatus = bus.read(0x1c);
            if (!(r.completion & 0x10000U)) {
                result = (r.commandStatus & 2) ? "admin-fatal" : "timeout";
                break;
            }
            if ((r.completion & 0xffffU) != r.cid || (cq[2] >> 16)) { result = "bad-cqe"; break; }
            bus.write(0x1004, n + 1);
            if ((r.completion >> 17) & 0x7ffU) { result = "command"; break; }
            bus.sync(data, 4096);
            const uint8_t *bytes = reinterpret_cast<const uint8_t *>(data);
            if (n == 0) {
                if ((data[0] & 0xffffU) != (r.id & 0xffffU)) { result = "bad-id"; break; }
                for (unsigned j = 0; j < 40; ++j) {
                    const uint8_t c = bytes[24 + j];
                    r.model[j] = c >= 32 && c < 127 ? char(c) : ' ';
                }
                for (int j = 39; j >= 0 && r.model[j] == ' '; --j) r.model[j] = 0;
                r.namespaces = data[129];
            } else if (n == 1) {
                r.nsid = data[0];
                if (!r.nsid || r.nsid == UINT32_MAX) { result = "no-ns"; break; }
            } else {
                const unsigned format = bytes[26] & 15U;
                const unsigned shift = bytes[130 + 4 * format];
                r.blocks = data[0] | (uint64_t(data[1]) << 32);
                if (format > bytes[25] || shift < 9 || shift > 31 || !r.blocks ||
                    r.blocks > (UINT64_MAX >> shift)) { result = "bad-ns"; break; }
                r.sector = 1U << shift;
                result = "identified";
                if (r.enableIo) {
                    if (bytes[128 + format * 4] || bytes[129 + format * 4] || (bytes[29] & 7U))
                        result = "metadata";
                    else result = startIo(bus, r, pages);
                }
            }
        }
        bus.write(0x14, 0x00464001);
        if (!waitStatus(12,8,5000)) return "shutdown-timeout";
    }
    bus.write(0x14, 0);
    if (!waitStatus(1, 0, timeout)) return "disable-timeout";
    return result;
}

template <typename Bus>
const char *readController(Bus &bus, Report &r) {
    if (!bus.map(r.mapped, r.identify ? 8192 : 4096)) return "mmio";
    r.capLo = bus.read(0);
    r.capHi = bus.read(4);
    r.version = bus.read(8);
    r.cc = bus.read(0x14);
    r.csts = bus.read(0x1c);
    if (!r.version || r.version == UINT32_MAX || r.capLo == UINT32_MAX ||
        !(r.capLo & 0xffffU) || r.capHi == UINT32_MAX || r.csts == UINT32_MAX) return "invalid";
    if (r.csts & 2U) return "fatal";
    if (r.csts & 12U) return "shutdown";
    if ((r.cc ^ r.csts) & 1U) return "transition";
    if (!(r.csts & 1U)) return "disabled";
    r.aqa = bus.read(0x24);
    r.asq = bus.read(0x28) | (uint64_t(bus.read(0x2c)) << 32);
    r.acq = bus.read(0x30) | (uint64_t(bus.read(0x34)) << 32);
    if (bus.read(0x14) != r.cc || bus.read(0x1c) != r.csts) return "changed";
    r.admin = queueLayout(r);
    if (r.identify) {
        if (!r.temporary || r.mapped != 0x3de00000 || r.command != 6 ||
            r.cc != 0x460001 || r.csts != 1 || r.version != 0x10300 ||
            (r.capHi & 0xf002fU) != 0x20 || (r.capLo & 0xffff) < 15 ||
            strcmp(r.admin, "configured") || r.aqa != 0x10001) return "profile";
        return bus.runIdentify(r);
    }
    return "ready";
}

// Keep DBI mapped separately so restoration also works after a failed BAR map.
// Only use outbound region 0 when disabled. Never repurpose a firmware window.
template <typename Bus>
const char *temporaryProbe(Bus &bus, Bus &dbi, Report &r, uint32_t addr) {
    if (addr < kMem || addr >= kEnd || !dbi.map(kDbi, 0x2000)) return "atu-range";
    const uint32_t base = addr & ~0xffffU, limit = base + 0xffffU;
    constexpr unsigned ob = 0x1000;
    if (dbi.read(ob + 4) & kOn) return "atu-busy";
    for (unsigned i = 1; i < 8; ++i) {
        const unsigned off = ob + i * 0x200;
        const uint32_t ctl = dbi.read(off + 4);
        if (!(ctl & kOn) || ctl == UINT32_MAX || dbi.read(off + 12)) continue;
        if (dbi.read(off + 8) <= limit && (dbi.read(off + 32) || dbi.read(off + 16) >= base))
            return "atu-overlap";
    }
    if (!(dbi.read(0x72c) & 16U)) return "link-lost";
    const unsigned offsets[] = {8, 12, 16, 32, 20, 24, 0};
    const uint32_t values[] = {base, 0, limit, 0, base, 0, 0};
    uint32_t saved[7];
    const uint32_t oldCtrl = dbi.read(ob + 4);
    if (oldCtrl & kOn) return "atu-busy";
    for (unsigned i = 0; i < 7; ++i) saved[i] = dbi.read(ob + offsets[i]);
    for (unsigned i = 0; i < 7; ++i) dbi.write(ob + offsets[i], values[i]);
    bool matches = true;
    for (unsigned i = 0; i < 7; ++i)
        if (dbi.read(ob + offsets[i]) != values[i]) matches = false;
    const char *result = "atu-verify";
    if (matches) {
        dbi.write(ob + 4, kOn);
        result = "atu-enable";
        if (dbi.enabled(true) && (dbi.read(0x72c) & 16U)) {
            r.temporary = 1;
            r.mapped = addr;
            result = readController(bus, r);
        }
        dbi.write(ob + 4, 0);
        if (!dbi.enabled(false)) return "atu-disable";
    }
    for (unsigned i = 0; i < 7; ++i) dbi.write(ob + offsets[i], saved[i]);
    dbi.write(ob + 4, oldCtrl);
    for (unsigned i = 0; i < 7; ++i)
        if (dbi.read(ob + offsets[i]) != saved[i]) return "atu-restore";
    return dbi.read(ob + 4) == oldCtrl ? result : "atu-restore";
}

// Endpoint writes and DMA are restricted to the explicit Identify boot mode.
template <typename Bus>
const char *probe(Bus &bus, Report &r, Bus *dbi = nullptr) {
    if (!bus.map(0x0f180000, 0x10000)) return "tlmm";
    r.pins = (bus.read(0x7004) & 3U) | ((bus.read(0xf004) & 3U) << 4); // GPIO135,143
    if (!bus.map(0x0019d000, 0x1000)) return "gcc";
    r.power = bus.read(4);
    const uint32_t clocks[] = {0x24, 0x14, 0x10, 0x28, 0x1c, 0x30};
    for (unsigned i = 0; i < 6; ++i)
        if (bus.read(clocks[i]) & kOn) r.halted |= 1U << i;
    if (r.power == UINT32_MAX || !(r.power & kOn) || (bus.read(0) & 1U)) return "power";
    if (r.halted & 0x0fU) return "clocks";
    if (!bus.map(kDbi, 0x2000)) return "dbi";
    if ((bus.read(8) >> 16) != 0x0604) return "bridge";
    r.link = bus.read(0x80) >> 16;
    r.debug = bus.read(0x728) & 0x3fU;
    if (!(bus.read(0x72c) & 0x10U) || !(r.link & 0x3f0U) || (r.link & 0x800U)) return "link";
    const uint32_t buses = bus.read(0x18);
    if (((buses >> 8) & 255U) != 1 || !(buses & 0xff0000U)) return "bus";
    const uint32_t bridge = bus.read(0x20);
    const bool decode = (bus.read(4) & 2U) != 0;
    Region regions[8] = {};
    bool cfg = false;
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned off = 0x1000 + i * 0x200;
        const uint32_t ctrl = bus.read(off + 4);
        if (!(ctrl & kOn) || ctrl == UINT32_MAX || bus.read(off + 12)) continue;
        const uint32_t type = bus.read(off) & 31U;
        Region &w = regions[i];
        w = {type, bus.read(off + 8), bus.read(off + 16),
             bus.read(off + 20) | (uint64_t(bus.read(off + 24)) << 32)};
        r.windows |= 1U << i;
        r.types |= (type & 15U) << (4 * i);
        if (!type && !r.firstLimit) {
            r.firstBase = w.base;
            r.firstLimit = w.limit;
            r.firstTarget = static_cast<uint32_t>(w.target);
        }
        if (type == 4 && w.base == kCfg && w.limit >= kCfg + 4095 &&
            w.target == (1U << 24)) cfg = true;
    }
    if (!cfg) return "cfg-atu";
    if (!bus.map(kCfg, 4096)) return "cfg";
    r.id = bus.read(0);
    if (!(r.id & 0xffffU) || (r.id & 0xffffU) == 0xffffU) return "absent";
    r.classCode = bus.read(8) >> 8;
    if (r.id!=0x1001126f || r.classCode != 0x010802) return "class";
    r.bar = bus.read(0x10);
    const uint32_t kind = r.bar & 7U;
    if ((kind != 0 && kind != 4) || (kind == 4 && bus.read(0x14))) return "bar-type";
    const uint32_t addr = r.bar & ~15U;
    r.command = bus.read(4) & 0xffffU;
    if (!addr || (addr & 4095U) || !decode || !(r.command & 2U)) return "decode";
    if (addr < ((bridge & 0xfff0U) << 16) || addr > (bridge | 0xfffffU)) return "bridge-mem";
    for (const Region &w : regions) {
        if (w.type || w.limit < w.base || addr < w.target) continue;
        const uint64_t pa = w.base + (addr - w.target);
        if (pa >= kMem && pa + 4095 < kEnd && !(pa & 4095U) && pa + 4095 <= w.limit) {
            r.mapped = static_cast<uint32_t>(pa);
            break;
        }
    }
    if (r.mapped) return readController(bus, r);
    return dbi ? temporaryProbe(bus, *dbi, r, addr) : "mem-atu";
}
} // namespace GaokunNvme
