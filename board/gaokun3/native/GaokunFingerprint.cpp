// SPDX-License-Identifier: GPL-2.0
// Gaokun3 GDIX5125 acquisition only. No generic SCM, SPI or memory interface.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <libkern/OSKextLibPrivate.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#include "GaokunFirmwareFile.h"
#include "GaokunPinnedDma.h"
#include "GaokunFpProtocol.h"
#include "GaokunFpScm.h"
#include "QcomScm.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern unsigned long gPhysBase, real_phys_size;
vm_map_address_t phystokv_range(uint64_t, vm_size_t *);
uint64_t kvtophys(vm_offset_t);
void gaokun_fp_static_init(void) __asm__("__GLOBAL__sub_I_GaokunFingerprint.cpp");
void gaokun_fp_sysctl_install(void);
void gaokun_fp_start(void);
int gaokun_fp_status(char *, size_t);
// Static arm64e kernel links cannot leave weak_import unresolved when the
// optional BioUnlock AppleKeyStoreState provider is absent. Provide a weak
// sentinel fallback (-2) so default builds link cleanly while BioUnlock-enabled
// builds override it with a strong symbol.
__attribute__((weak)) int native_aks_bio_unlocked(void) { return -2; }
}

namespace {
using namespace gkfp;
IOLock *fp_lock;
IOUserClient *active;
bool quarantined, started;
const char *status = "publish-failed", *failStage = "none";
unsigned strap = 4, lastChip;
uint64_t dbgFn = 0, dbgX0 = 0, dbgR0 = 0, dbgR1 = 0, dbgR2 = 0, dbgPa = 0;

bool goodix() {
    // Map just the 16K page covering GPIO60..63. Preserve firmware pinmux and bias.
    constexpr uint64_t pa = 0x0f100000 + 60 * 0x1000;
    auto *dev = IODeviceMemory::withRange(pa, 0x4000);
    auto *map = dev ? dev->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
    OSSafeReleaseNULL(dev);
    strap = 4;
    if (map && map->getPhysicalAddress() == pa && map->getLength() == 0x4000 &&
        map->getVirtualAddress()) {
        auto *p = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
        auto pins = [p]() { return ((p[0x1004/4] & 1) << 1) | (p[0x2004/4] & 1); };
        const unsigned first = pins();
        IODelay(10);
        if (first == pins()) strap = first;
    }
    OSSafeReleaseNULL(map);
    return strap == 2;
}

struct Monitor {
    bool operator()(const Call &call, Reply &reply) const {
        for (unsigned busy = 0; busy <= 20; ++busy) {
            uint64_t fn = call.fn, token = 0;
            for (unsigned resume = 0; resume < 1024; ++resume) {
                register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = call.args,
                    x2 __asm__("x2") = call.a, x3 __asm__("x3") = call.b,
                    x4 __asm__("x4") = call.c, x5 __asm__("x5") = call.ext,
                    x6 __asm__("x6") = token, x7 __asm__("x7") = 0;
                __asm__ volatile("dsb sy\n\tsmc #0\n\tisb"
                    : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),"+r"(x4),"+r"(x5),"+r"(x6),"+r"(x7)
                    : : "x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","cc","memory");
                if (x0 == QCOM_SCM_INTERRUPTED) {
                    fn = x0;
                    token = x6;
                    if (resume == 1023) return false;
                    continue;
                }
                dbgFn = call.fn; dbgX0 = x0; dbgR0 = x1; dbgR1 = x2; dbgR2 = x3;
                if (int32_t(x0) == QCOM_SCM_V2_EBUSY) break;
                if (x0) return false;
                reply = {x1,x2,x3};
                return true;
            }
            IOSleep(30);
        }
        return false;
    }
};

// Dedicated aligned whole pages, normal write-back. No mixed cache attributes.
struct Span { void *cpu; uint64_t pa; size_t bytes; };
bool allocate(gaokun::PinnedDma &dma, Span &s, size_t size, uint64_t mask) {
    return vm_first_phys < (1ull << 32) && dma.take(s, size, false, mask) &&
        dma32(s.pa, size) && dma.verify(s, false);
}

void syncRange(void *p, size_t len, bool invalidateOnly = false) {
    __asm__ volatile("dsb sy" ::: "memory");
    for (uintptr_t a = uintptr_t(p); a < uintptr_t(p)+len; a += 64) {
        if (invalidateOnly) __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

bool flushImage(const Span &s) {
    // 9ab87dde: APP_START takes a bare PA. Clean and invalidate both aliases.
    if (s.pa < gPhysBase || real_phys_size < s.bytes ||
        s.pa-gPhysBase > real_phys_size-s.bytes) return false;
    syncRange(s.cpu, s.bytes);
    for (size_t off = 0; off < s.bytes; off += PAGE_SIZE) {
        vm_size_t size = PAGE_SIZE;
        auto va = phystokv_range(s.pa+off, &size);
        if (!va || size != PAGE_SIZE || kvtophys(va) != s.pa+off) return false;
        syncRange(reinterpret_cast<void *>(va), size);
    }
    return true;
}


constexpr uint32_t shmBridgeCreate = 0x42000c1e; // SMC64 SiP SVC_MP(0x0c) CMD_SHM_BRIDGE_CREATE(0x1e)
constexpr uint64_t scmPermRw = 0x6;
constexpr uint64_t scmVmidHlos = 0x3;

bool createShmBridge(Monitor &m, uint64_t pa, size_t size, uint64_t &handle) {
    handle = 0;
    const uint64_t pfn = pa | scmPermRw;
    // Try HLOS bridge first, then SELF_OWNER+HLOS (EL2 mode, commit b3713473).
    const uint64_t flags[2] = {
        uint64_t(size) | (1ull << 9),
        uint64_t(size) | (1ull << 1) | (scmPermRw << 2) | (1ull << 9)
    };
    for (int i = 0; i < 2; ++i) {
        Reply r{};
        if (m({shmBridgeCreate, 4, pfn, pfn, flags[i], scmVmidHlos}, r) && r.result == 0) {
            handle = r.type;
            return true;
        }
    }
    return false;
}


// Persistent 4 MiB stage + 2 MiB shared TZ pools (allocated & SHM-bridged once, never torn down).
constexpr size_t sharedPoolSize = 2u << 20;
IOBufferMemoryDescriptor *gStageMem = nullptr, *gSharedMem = nullptr;
Span gStageSpan{}, gSharedSpan{};
uint64_t gStageBridge = 0, gSharedBridge = 0;

bool ensureTzPools(Monitor &m) {
    if (gStageMem && gSharedMem) return true;
    gaokun::PinnedDma stageDma, sharedDma;
    Span st{}, sh{};
    status = "dma32";
    if (!allocate(stageDma, st, imageSize, 0xffc00000ULL) || (st.pa & (imageSize - 1)) ||
        !allocate(sharedDma, sh, sharedPoolSize, 0xffe00000ULL) || (sh.pa & (sharedPoolSize - 1)))
        return false;
    memset(st.cpu, 0, imageSize);
    memset(sh.cpu, 0, sharedPoolSize);
    status = "linear-alias";
    if (!flushImage(st) || !flushImage(sh)) return false;
    uint64_t b1 = 0, b2 = 0;
    status = "shm-stage";
    if (!createShmBridge(m, st.pa, imageSize, b1)) return false;
    status = "shm-shared";
    if (!createShmBridge(m, sh.pa, sharedPoolSize, b2)) {
        // Keep stageDma retained rather than deleting an active bridge on XNU RAM.
        stageDma.retainForReboot();
        return false;
    }
    IOMemoryMap *u1 = nullptr, *u2 = nullptr;
    stageDma.detach(gStageMem, u1);
    sharedDma.detach(gSharedMem, u2);
    gStageSpan = st;
    gSharedSpan = sh;
    gStageBridge = b1;
    gSharedBridge = b2;
    return true;
}

struct Transport {
    Monitor monitor;
    Wire wire{};
    Span shared{};
    u32 app = 0;
    bool loaded = false;
    bool stuck = false;
    static void sleep(unsigned msec) { IOSleep(msec); }
    static uint64_t ms() {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
        return ns / 1000000;
    }

    bool load(u8 *cfg) {
        static const u8 taHash[32] = {
            0xb0,0x81,0x54,0x3c,0x7b,0x6a,0xe4,0x36,0x09,0x69,0x00,0x78,0x36,0x74,0x76,0x01,
            0xe8,0xc4,0x8e,0xc4,0x8a,0x83,0x35,0xa5,0x47,0x9e,0x45,0xec,0x0e,0x34,0x35,0x5a};
        static const u8 cfgHash[32] = {
            0x27,0x35,0x37,0x37,0x8e,0x75,0x9c,0xc1,0x9b,0x82,0x9c,0x6c,0x5a,0x3b,0x52,0x26,
            0xda,0x60,0x3b,0x55,0xf9,0x6b,0xe6,0xbc,0xdf,0x9a,0x2e,0x66,0xc6,0xc2,0x67,0x25};
        lastChip = 0;
        status = "strap";
        if (!goodix()) return false;
        gaokun::FirmwareFile ta, config;
        status = "firmware";
        if (!config.load("/private/var/ngpu/fingerprint/gaokun3-goodix-cfg.bin", GDX_CFG_LEN, cfgHash) ||
            !ta.load("/private/var/ngpu/fingerprint/fingerpr.mbn", 3669575, taHash)) return false;
        memcpy(cfg, config.data, GDX_CFG_LEN);

        if (!ensureTzPools(monitor)) return false;
        shared = gSharedSpan;
        memset(gSharedSpan.cpu, 0, 2 * ioSize + 0x4000);
        syncRange(gSharedSpan.cpu, 2 * ioSize + 0x4000);
        memset(gStageSpan.cpu, 0, imageSize);
        memcpy(gStageSpan.cpu, ta.data, ta.size);
        status = "linear-alias";
        if (!flushImage(gStageSpan)) return false;

        Reply reply{};
        dbgPa = gStageSpan.pa;
        status = "app-start";
        auto result = invoke(monitor, {appStart, 3, 0, ta.size, gStageSpan.pa, 0}, reply);
        if (result == Outcome::Rejected) return false;
        if (result != Outcome::Success || reply.type != 0xee01 || reply.data > UINT32_MAX) {
            stuck = true;
            return false;
        }
        app = u32(reply.data);
        loaded = true;
        auto *p = static_cast<u8 *>(shared.cpu);
        wire = {p, p + ioSize, 0, 0, 0};
        status = "init";
        return true;
    }

    bool send() {
        auto *ext = reinterpret_cast<uint64_t *>(wire.rsp + ioSize);
        ext[0] = shared.pa + ioSize;
        ext[1] = wire.rspSize;
        syncRange(ext, 64);
        syncRange(wire.req, wire.reqSize);
        syncRange(wire.rsp, wire.rspSize);
        const u32 args = qcom_scm_args(5, QCOM_SCM_VAL, QCOM_SCM_RW, QCOM_SCM_VAL) |
                         (QCOM_SCM_RW << 10);
        Reply reply{};
        auto result = invoke(monitor, {appSend, args, app, shared.pa, wire.reqSize,
                                       shared.pa + 2 * ioSize}, reply);
        if (result != Outcome::Success) return false;
        syncRange(wire.rsp, wire.rspSize, true);
        return true;
    }

    void clearResponse() {
        wipe(wire.rsp, ioSize);
        syncRange(wire.rsp, ioSize);
    }

    bool shutdown() {
        if (stuck) return false;
        if (!loaded) return true;
        Reply reply{};
        if (invoke(monitor, {appShutdown, 1, app, 0, 0, 0}, reply) != Outcome::Success) {
            stuck = true;
            return false;
        }
        wipe(shared.cpu, 2 * ioSize + 0x4000);
        syncRange(shared.cpu, 2 * ioSize + 0x4000);
        loaded = false;
        shared = {};
        wire = {};
        app = 0;
        return true;
    }
};
} // namespace

class GaokunFingerprint : public IOService {
    OSDeclareDefaultStructors(GaokunFingerprint)
};
OSDefineMetaClassAndStructors(GaokunFingerprint, IOService)


// 26C62 com.apple.driver.AppleCredentialManager __TEXT_EXEC offsets
// Verified directly against 26C62 kernelcache LC_SYMTAB.
struct GkAcmApi {
    uintptr_t contextCreateWithExternalForm;
    uintptr_t contextDelete;
    uintptr_t contextAddCredentialWithScope;
    uintptr_t credentialCreate;
    uintptr_t credentialDelete;
    uintptr_t credentialSetProperty;
    uintptr_t processRawCommand;
    uintptr_t envSetVariable;
};

static GkAcmApi gGkAcmApi;
static constexpr uint64_t kGkAcmContextCreateWithExternalFormOff = 0x7b340;
static constexpr uint64_t kGkAcmContextDeleteOff = 0x7b420;
static constexpr uint64_t kGkAcmCredentialCreateOff = 0x7bc68;
static constexpr uint64_t kGkAcmCredentialDeleteOff = 0x7bd20;
static constexpr uint64_t kGkAcmCredentialSetPropertyOff = 0x74680;
static constexpr uint64_t kGkAcmLibCallAddCredentialWithScopeOff = 0x73110;
static constexpr uint64_t kGkAcmProcessRawCommandOff = 0xd280;
static constexpr uint64_t kGkAcmEnvSetVariableOff = 0x374f0;

static constexpr uint32_t kGkAcmCredTypeBiometryMatched = 3u;
static constexpr uint32_t kGkAcmBioFlagTouchId = 0x04u;
static constexpr uint32_t kGkAcmScopeContext = 1u;
static constexpr uint32_t kGkAcmPropKeybagUuid = 0x0064u;
static constexpr uint32_t kGkAcmPropBioFlags = 0x0065u;
static constexpr uint32_t kGkAcmPropBioIdentityUuid = 0x012Cu;
static constexpr uint32_t kGkAcmPropBioDbHash = 0x012Du;
static constexpr uint32_t kGkAcmPropBioCatacombUuid = 0x012Eu;
static constexpr uint32_t kGkAcmPropBioUserId = 0x0131u;

static uint64_t gk_acm_call4(uintptr_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uintptr_t x16 __asm__("x16") = fn;
    __asm__ volatile("blr x16"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
                     : "r"(x16)
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                       "x13", "x14", "x15", "x17", "x30", "memory", "cc");
    return x0;
}

static uint64_t gk_acm_call5(uintptr_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uintptr_t x16 __asm__("x16") = fn;
    __asm__ volatile("blr x16"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4)
                     : "r"(x16)
                     : "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
                       "x13", "x14", "x15", "x17", "x30", "memory", "cc");
    return x0;
}

static int gk_acm_transport(void *transportCtx, uint8_t opcode, void *reserved,
                            const void *inData, size_t inLen, void *outData, size_t *ioOutLen) {
    (void)transportCtx;
    (void)reserved;
    if (inLen > 4096u) return -3;
    const size_t total = 8u + inLen;
    uint8_t *cmd = static_cast<uint8_t *>(IOMallocData(total));
    if (!cmd) return -5;
    const uint32_t magic = 0x53435244u;
    memcpy(cmd, &magic, 4u);
    cmd[4] = opcode;
    cmd[5] = 0u;
    cmd[6] = 0u;
    cmd[7] = 0x02u;
    if (inData && inLen > 0u) memcpy(cmd + 8u, inData, inLen);
    uint32_t outLen32 = ioOutLen ? static_cast<uint32_t>(*ioOutLen) : 0u;
    int rc = static_cast<int>(gk_acm_call5(gGkAcmApi.processRawCommand,
                                           reinterpret_cast<uintptr_t>(cmd), total,
                                           reinterpret_cast<uintptr_t>(outData),
                                           reinterpret_cast<uintptr_t>(&outLen32),
                                           0xFFFFFFFFFFFFFFFFull));
    if (ioOutLen) *ioOutLen = outLen32;
    IOFreeData(cmd, total);
    return rc;
}

static uint64_t gk_acm_transport_bits(void) {
#if __has_feature(ptrauth_calls)
    void *transport = ptrauth_strip(reinterpret_cast<void *>(&gk_acm_transport),
                                    ptrauth_key_function_pointer);
    transport = ptrauth_sign_unauthenticated(transport, ptrauth_key_function_pointer, 0xc82);
    uint64_t bits = 0;
    memcpy(&bits, &transport, sizeof(bits));
    return bits;
#else
    auto fn = &gk_acm_transport;
    uint64_t bits = 0;
    memcpy(&bits, &fn, sizeof(bits));
    return bits;
#endif
}

static bool gk_resolve_acm_api(void) {
    if (gGkAcmApi.contextCreateWithExternalForm) return true;
    OSKextLoadedKextSummaryHeader *summaries = gLoadedKextSummaries;
    if (!summaries) {
        IOLog("[gaokun_fp] ACM kext summaries unavailable\n");
        return false;
    }
    uintptr_t textExec = 0;
    size_t textExecSize = 0;
    for (uint32_t i = 0; i < summaries->numSummaries; i++) {
        OSKextLoadedKextSummary *summary = &summaries->summaries[i];
        if (strncmp(summary->name, "com.apple.driver.AppleCredentialManager", sizeof(summary->name)) == 0) {
            textExec = static_cast<uintptr_t>(summary->text_exec_address);
            textExecSize = static_cast<size_t>(summary->text_exec_size);
            break;
        }
    }
    if (!textExec) {
        IOLog("[gaokun_fp] AppleCredentialManager kext not found\n");
        return false;
    }
    struct Entry { uintptr_t *slot; uint64_t offset; };
    GkAcmApi api{};
    const Entry entries[] = {
        {&api.contextCreateWithExternalForm, kGkAcmContextCreateWithExternalFormOff},
        {&api.contextDelete, kGkAcmContextDeleteOff},
        {&api.contextAddCredentialWithScope, kGkAcmLibCallAddCredentialWithScopeOff},
        {&api.credentialCreate, kGkAcmCredentialCreateOff},
        {&api.credentialDelete, kGkAcmCredentialDeleteOff},
        {&api.credentialSetProperty, kGkAcmCredentialSetPropertyOff},
        {&api.processRawCommand, kGkAcmProcessRawCommandOff},
        {&api.envSetVariable, kGkAcmEnvSetVariableOff},
    };
    for (const Entry &entry : entries) {
        if (entry.offset >= textExecSize) {
            IOLog("[gaokun_fp] ACM offset 0x%llx outside kext\n", (unsigned long long)entry.offset);
            return false;
        }
        uintptr_t addr = textExec + static_cast<uintptr_t>(entry.offset);
        if (*reinterpret_cast<volatile uint32_t *>(addr) != 0xd503245fu) {
            IOLog("[gaokun_fp] ACM offset 0x%llx failed BTI prologue check\n", (unsigned long long)entry.offset);
            return false;
        }
        *entry.slot = addr;
    }
    gGkAcmApi = api;
    return true;
}

static IOReturn gk_acm_add_match(const gkfp::AcmMatch *in) {
    if (!in || in->acm_context_len == 0u || in->acm_context_len > sizeof(in->acm_context))
        return kIOReturnBadArgument;
    if (!gk_resolve_acm_api()) return kIOReturnUnsupported;
    void *ctx = reinterpret_cast<void *>(static_cast<uintptr_t>(
        gk_acm_call4(gGkAcmApi.contextCreateWithExternalForm,
                     reinterpret_cast<uintptr_t>(in->acm_context), in->acm_context_len, 0, 0)));
    if (!ctx) {
        IOLog("[gaokun_fp] ACM context rejected len=%u\n", in->acm_context_len);
        return kIOReturnBadArgument;
    }
    void *cred = nullptr;
    int rc = static_cast<int>(gk_acm_call4(gGkAcmApi.credentialCreate, kGkAcmCredTypeBiometryMatched,
                                           reinterpret_cast<uintptr_t>(&cred), 0, 0));
    if (rc != 0 || !cred) {
        if (cred) (void)gk_acm_call4(gGkAcmApi.credentialDelete, reinterpret_cast<uintptr_t>(cred), 0, 0, 0);
        (void)gk_acm_call4(gGkAcmApi.contextDelete, reinterpret_cast<uintptr_t>(ctx), 0, 0, 0);
        return kIOReturnNoMemory;
    }
    uint32_t bioFlags = kGkAcmBioFlagTouchId;
    uint32_t uid = in->user_id;
    if (rc == 0) rc = static_cast<int>(gk_acm_call4(gGkAcmApi.credentialSetProperty, reinterpret_cast<uintptr_t>(cred),
                                                    kGkAcmPropBioFlags, reinterpret_cast<uintptr_t>(&bioFlags), sizeof(bioFlags)));
    if (rc == 0) rc = static_cast<int>(gk_acm_call4(gGkAcmApi.credentialSetProperty, reinterpret_cast<uintptr_t>(cred),
                                                    kGkAcmPropBioIdentityUuid, reinterpret_cast<uintptr_t>(in->identity_uuid), 16u));
    if (rc == 0) rc = static_cast<int>(gk_acm_call4(gGkAcmApi.credentialSetProperty, reinterpret_cast<uintptr_t>(cred),
                                                    kGkAcmPropBioCatacombUuid, reinterpret_cast<uintptr_t>(in->catacomb_uuid), 16u));
    if (rc == 0) rc = static_cast<int>(gk_acm_call4(gGkAcmApi.credentialSetProperty, reinterpret_cast<uintptr_t>(cred),
                                                    kGkAcmPropBioDbHash, reinterpret_cast<uintptr_t>(in->db_hash), 32u));
    if (rc == 0) rc = static_cast<int>(gk_acm_call4(gGkAcmApi.credentialSetProperty, reinterpret_cast<uintptr_t>(cred),
                                                    kGkAcmPropBioUserId, reinterpret_cast<uintptr_t>(&uid), sizeof(uid)));
    if (rc == 0) rc = static_cast<int>(gk_acm_call4(gGkAcmApi.credentialSetProperty, reinterpret_cast<uintptr_t>(cred),
                                                    kGkAcmPropKeybagUuid, reinterpret_cast<uintptr_t>(in->keybag_uuid), 16u));
    if (rc == 0) {
        uint8_t biometryMask = 1u;
        int envRc = static_cast<int>(gk_acm_call4(gGkAcmApi.envSetVariable, 0x10000000000ull, 6u,
                                                  reinterpret_cast<uintptr_t>(&biometryMask), sizeof(biometryMask)));
        if (envRc != 0) IOLog("[gaokun_fp] ACM biometry availability set failed rc=%d\n", envRc);
    }
    if (rc == 0) {
        uint32_t scope = in->acm_scope ? in->acm_scope : kGkAcmScopeContext;
        uint32_t dummyTransportCtx = 0;
        rc = static_cast<int>(gk_acm_call5(gGkAcmApi.contextAddCredentialWithScope, gk_acm_transport_bits(),
                                           reinterpret_cast<uintptr_t>(&dummyTransportCtx),
                                           reinterpret_cast<uintptr_t>(ctx), reinterpret_cast<uintptr_t>(cred), scope));
    }
    (void)gk_acm_call4(gGkAcmApi.credentialDelete, reinterpret_cast<uintptr_t>(cred), 0, 0, 0);
    (void)gk_acm_call4(gGkAcmApi.contextDelete, reinterpret_cast<uintptr_t>(ctx), 0, 0, 0);
    if (rc != 0) {
        IOLog("[gaokun_fp] ACM biometry credential add failed rc=%d uid=%u len=%u\n",
              rc, uid, in->acm_context_len);
        return kIOReturnError;
    }
    return kIOReturnSuccess;
}

class GaokunFingerprintUserClient : public IOUserClient {
    OSDeclareDefaultStructors(GaokunFingerprintUserClient)
    task_t owner = nullptr;
    Transport io{};
    gkfp::Sensor<Transport> sensor{io};
    gkfp::Frame *frame = nullptr;

    void closeSession() {
        IOLockLock(fp_lock);
        if (active == this) {
            if (!sensor.stop(false)) {
                if (!strcmp(failStage, "none")) failStage = status;
                status = "quarantined";
                quarantined = true;
            } else if (!strcmp(status, "ready") || !strcmp(status, "open")) status = "closed";
            active = nullptr;
        }
        IOLockUnlock(fp_lock);
    }

    static bool arguments(uint32_t op, IOExternalMethodArguments *a) {
        if (!a || a->asyncWakePort || a->scalarInputCount || a->structureInputSize ||
            a->structureInputDescriptor || a->scalarOutputCount != (op == gkfp::Poll ? 1u : 0u) ||
            (a->scalarOutputCount && !a->scalarOutput)) return false;
        if (op != gkfp::Capture && op != gkfp::Baseline) return !a->structureOutputSize && !a->structureOutputDescriptor;
        return a->structureOutputDescriptor &&
            a->structureOutputDescriptor->getLength() == sizeof(gkfp::Frame);
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *props) override {
        if (type || task != current_task() ||
            clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess ||
            !IOUserClient::initWithTask(task, security, type, props)) return false;
        owner = task;
        frame = static_cast<gkfp::Frame *>(IOMallocData(sizeof(gkfp::Frame)));
        return frame != nullptr;
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(GaokunFingerprint, provider) || !IOUserClient::start(provider)) return false;
        IOLockLock(fp_lock);
        bool ok = !active && !quarantined;
        if (ok) {
            active = this;
            status = "open";
        }
        IOLockUnlock(fp_lock);
        return ok;
    }
    IOReturn clientClose() override {
        closeSession();
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }
    void free() override {
        closeSession();
        if (frame) IOFreeData(frame, sizeof(*frame));
        IOUserClient::free();
    }
    IOReturn externalMethod(uint32_t op, IOExternalMethodArguments *a,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (owner != current_task() ||
            clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return kIOReturnNotPermitted;
        if (op == gkfp::ArmBioUnlock) {
            if (a->scalarInputCount || a->scalarOutputCount || a->structureInputSize || a->structureOutputSize)
                return kIOReturnBadArgument;
            int bioRc = native_aks_bio_unlocked();
            if (bioRc == -2) return kIOReturnUnsupported;
            if (bioRc != 0) IOLog("[gaokun_fp] native_aks_bio_unlocked rc=%d\n", bioRc);
            return bioRc == 0 ? kIOReturnSuccess : kIOReturnNotPermitted;
        }
        if (op == gkfp::AddAcmMatch) {
            if (a->scalarInputCount || a->scalarOutputCount || a->structureOutputSize ||
                !a->structureInput || a->structureInputSize != sizeof(gkfp::AcmMatch))
                return kIOReturnBadArgument;
            return gk_acm_add_match(static_cast<const gkfp::AcmMatch *>(a->structureInput));
        }
        IOLockLock(fp_lock);
        IOReturn rc = kIOReturnNotOpen;
        if (active == this && !quarantined) {
            unsigned event = 0;
            bool valid = arguments(op, a);
            bool ok = valid ? sensor.run(op, event, frame) : sensor.stop(true);
            if (ok && op == gkfp::Poll) a->scalarOutput[0] = event;
            if (ok && (op == gkfp::Capture || op == gkfp::Baseline)) {
                auto *out = a->structureOutputDescriptor;
                ok = out->prepare(kIODirectionIn) == kIOReturnSuccess;
                if (ok) {
                    ok = out->writeBytes(0, frame, sizeof(*frame)) == sizeof(*frame);
                    if (out->complete(kIODirectionIn) != kIOReturnSuccess) ok = false;
                }
                if (ok) a->structureOutputDescriptorSize = sizeof(*frame);
                else sensor.stop(true);
            }
            wipe(frame, sizeof(*frame));
            if (sensor.state == gkfp::State::Quarantined) {
                failStage = status;
                quarantined = true;
                status = "quarantined";
            } else if (ok) {
                if (op == gkfp::Init) lastChip = sensor.chip;
                status = op == gkfp::Shutdown ? "closed" : "ready";
            } else if (op != gkfp::Init || !valid) status = "operation-failed";
            rc = ok ? kIOReturnSuccess : valid ? kIOReturnIOError : kIOReturnBadArgument;
        }
        IOLockUnlock(fp_lock);
        return rc;
    }
};
OSDefineMetaClassAndStructors(GaokunFingerprintUserClient, IOUserClient)

extern "C" int gaokun_fp_status(char *buf, size_t size) {
    IOLockLock(fp_lock);
    int n = snprintf(buf, size, "status=%s fail=%s straps=%s chip=0x%x open=%u" GKFP_ABI_TOKEN "fn=0x%llx x0=0x%llx r0=0x%llx r1=0x%llx r2=0x%llx pa=0x%llx",
                     status, failStage, strap == 2 ? "1/0" : strap == 1 ? "0/1" :
                     strap == 0 ? "0/0" : strap == 3 ? "1/1" : "unknown", lastChip, unsigned(active != nullptr),
                     (unsigned long long)dbgFn, (unsigned long long)dbgX0,
                     (unsigned long long)dbgR0, (unsigned long long)dbgR1,
                     (unsigned long long)dbgR2, (unsigned long long)dbgPa);
    IOLockUnlock(fp_lock);
    return n;
}


static IORegistryEntry *gGkMesaNode;
static void gaokun_fp_publish_mesa_node(void) {
    if (gGkMesaNode) return;
    IORegistryEntry *armio = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!armio) return;
    IOService *node = new IOService;
    if (node && node->init()) {
        node->setName("mesa");
        node->setName("mesa", gIODTPlane);
        OSData *name = OSData::withBytes("mesa", 5);
        if (name) { node->setProperty("name", name); name->release(); }
        if (node->attachToParent(armio, gIODTPlane)) {
            gGkMesaNode = node;
            IOLog("[gaokun_fp] published /arm-io/mesa\n");
        } else {
            node->release();
        }
    } else if (node) {
        node->release();
    }
    armio->release();
}

extern "C" void gaokun_fp_start(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("gk-fp", &enabled, sizeof(enabled)) || enabled != 1 ||
        __atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL)) return;
    fp_lock = IOLockAlloc();
    if (!fp_lock) return;
    gaokun_fp_sysctl_install();
    gaokun_fp_publish_mesa_node();
    void *mod = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!mod) return;
    gaokun_fp_static_init();
    if (OSMetaClass::postModLoad(mod) != kOSReturnSuccess) return;
    auto *platform = IOService::getPlatform();
    auto *svc = OSTypeAlloc(GaokunFingerprint);
    if (svc && platform && svc->init() && svc->attach(platform)) {
        if (svc->start(platform) && svc->setProperty("IOUserClientClass", "GaokunFingerprintUserClient")) {
            IOLockLock(fp_lock);
            status = "idle";
            IOLockUnlock(fp_lock);
            svc->registerService(kIOServiceSynchronous);
        } else svc->detach(platform);
    }
    OSSafeReleaseNULL(svc);
}

static IOLock *gGkKeybagLock = nullptr;
static IOLock *gk_keybag_lock_get(void) {
    IOLock *lk = __atomic_load_n(&gGkKeybagLock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&gGkKeybagLock, &expected, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    IOLockFree(fresh);
    return expected;
}
extern "C" int native_aks_per_user_not_found(void) { return 1; }
extern "C" int native_aks_soft_screen_lock(void) { return 1; }
extern "C" void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}
extern "C" void native_aks_keybag_lock(void) {
    if (IOLock *lk = gk_keybag_lock_get()) IOLockLock(lk);
}
extern "C" void native_aks_keybag_unlock(void) {
    if (IOLock *lk = __atomic_load_n(&gGkKeybagLock, __ATOMIC_ACQUIRE)) IOLockUnlock(lk);
}
extern "C" void *native_aks_keybag_alloc_scratch(size_t bytes) {
    return bytes ? IOMallocData(bytes) : nullptr;
}
extern "C" void native_aks_keybag_free_scratch(void *ptr, size_t bytes) {
    if (ptr && bytes) IOFreeData(ptr, bytes);
}
extern "C" int gk_xnu_copyin(uint64_t uaddr, void *kaddr, size_t len) __asm__("_copyin") __attribute__((weak_import));
extern "C" int native_aks_keybag_copyin(uint64_t uaddr, void *dst, size_t len) {
    if (!dst || len == 0) return 0;
    if (!&gk_xnu_copyin) return 14;
    return gk_xnu_copyin(uaddr, dst, len);
}
extern "C" uint64_t native_aks_keybag_now_seconds(void) {
    clock_sec_t sec = 0;
    clock_nsec_t nsec = 0;
    clock_get_calendar_nanotime(&sec, &nsec);
    return static_cast<uint64_t>(sec);
}
