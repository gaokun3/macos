// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A690Gmu.h"
#include "ArmSmmu4KStreams.h"
#include "ArmSmmu4KTableMemory.h"
#include "QcomMdt.h"
#include "QcomRpmh.h"

// One zero-initialized instance per cold boot. The device, buffers, owner
// and callbacks must remain pinned until the platform confirms full shutdown.
namespace gaokun {
enum class Step : unsigned {
    Empty,
    Preparing,
    Prepared,
    Claim,
    Power,
    Clocks,
    Bandwidth,
    Translation,
    Gmu,
    Gx,
    GxReady,
    CpPrepare,
    CpRing,
    CpInit,
    CpZap,
    CpSubmit,
    CpReadback,
    CpVerified
};
enum class Failure : unsigned {
    None,
    State,
    InvalidMemory,
    Firmware,
    Board,
    Table,
    NoOwner,
    Rails,
    Clock,
    Smmu,
    Hfi,
    Graphics,
    Ownership,
    Runtime
};
enum class Window : unsigned { Gcc, Gpucc, Gmu, Rscc, Pdc };
struct Span {
    void *cpu;
    uint64_t pa;
    size_t bytes;
};
struct Image {
    const uint8_t *data;
    size_t bytes;
};
struct Inputs {
    Image gmu, sqe, zap;
    Span heap, command, pt[2]; // GMU shared, dedicated CP, CB0 and CB1
};
// Admission is independent of slot ordering. No register access is needed
// to reject malformed leases before mapping any device windows.
inline bool validLease(const unsigned (&slots)[3], const unsigned (&asids)[2]) {
    if (!asids[0] || !asids[1] || asids[0]>255 || asids[1]>255 || asids[0]==asids[1])
        return false;
    for (unsigned i=0;i<3;++i) {
        if (slots[i]>=10) return false;
        for (unsigned j=0;j<i;++j) if (slots[j]==slots[i]) return false;
    }
    return true;
}
struct Device;
struct Lease {
    unsigned slots[3]; // SMR patterns 0/0xc00, 1/0xc00 and 5/0xc00
    unsigned asids[2];
    ArmSmmu4KIo io;
    Image cmdDb; // bounded, immutable copy from the platform
    int (*resolve)(Device &); // only after CX and the SMMU clocks are running
};
// Minimum per-client request only. Never overwrite shared votes with it.
// BCM y is a peak requirement for MC0/SH0 and a bit mask for ACV.
struct BcmDemand {
    uint32_t address, peak;
};
enum class Vote { Rails, Bandwidth };
struct Grant {
    uint32_t gfx, cx, mx, peakKbps, mc0, sh0, acv;
};
struct Power {
    uint32_t gfx_index, cx_index, mx_index, peak_kbps;
    uint64_t gpu_hz, gmu_hz;
    BcmDemand bcm[3];
};
struct Owner {
    void *cookie;
    // The provider must verify physical ownership, device identity, quiescence,
    // non-cacheable DMA mappings, coherency, global lock and fault handlers.
    int (*claim)(void *, const Inputs *, Lease *);
    int (*healthy)(void *);
    // Aggregate the requests with existing SoC votes and wait for actual ACKs.
    int (*power)(void *, Vote, const Power *, Grant *);
    int (*publish)(void *, const Span *);
    int (*read32)(void *, Window, size_t, uint32_t *);
    int (*write32)(void *, Window, size_t, uint32_t);
    int (*barrier)(void *);
    int (*nowUs)(void *, uint64_t *);
    int (*waitUs)(void *, unsigned);
    int (*arm)(void *, Step);
};
struct Bank {
    ArmSmmu4KConfig cfg;
    ArmSmmu4KResult tables;
    ArmSmmu4KAuditResult audit;
    ArmSmmu4KContextConfig ctx;
    ArmSmmu4KProgramResult program;
    ArmSmmu4KStream routes[8];
    ArmSmmu4KStreamState state;
    ArmSmmu4KStreamResult report;
    unsigned count;
};
struct Device {
    Inputs in;
    Bank bank[2];
    Lease lease;
    Owner owner;
    Power request;
    Grant grant;
    AdrenoHfiStartupConfig hfi;
    A690GmuConfig conf;
    A690GmuDevice gmu;
    A690GmuStartupResult start;
    A690GmuGxResult gx;
    QcomMdtImage zap;
    uint8_t metadata[8192];
    uint64_t metadataBytes;
    unsigned segments;
    unsigned claimed, poisoned, retain;
    uint32_t cpSubmissions, cpCompleted;
    Step step;
    Failure error;
    int detail;
};
constexpr size_t heapBytes = 0x1010000, commandBytes = 0x20000, tableBytes = 0x10000;
// A660 SQE large configuration, gaokun3/linux fc0dc32e a6xx_catalog.c.
// Only a non-secure CP is available on this board. Each record has room
// for 4 MiB GMEM plus the firmware save area. Two separate SMMU pages.
namespace priority {
constexpr size_t ring = commandBytes, fence = ring + 0x8000;
constexpr size_t smmu = fence + 0x1000, records = ring + 0x10000;
constexpr size_t stride = 5096 * 1024;
constexpr size_t bytes = records + 2 * stride;
static_assert(!(bytes & 0x3fff) && smmu + 8192 <= records);
}
constexpr uint64_t ringVa = 0x104000000ULL, fenceVa = ringVa + 0x8000;
constexpr uint64_t pwrupVa = fenceVa + 0x1000;
constexpr uint64_t scratchVa = ringVa + 0xc000, sqeVa = ringVa + 0x14000;
static_assert(pwrupVa == ringVa + 0x9000 && pwrupVa + 4096 <= scratchVa);
int auditTables(Device &, bool hardware);
Failure prepare(Device &, const Inputs &);
Failure start(Device &, const Owner &);
bool verifyCmdDb(const uint8_t *, size_t);
} // namespace gaokun
