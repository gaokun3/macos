// SPDX-License-Identifier: BSD-2-Clause-Patent
// Experimental single-mode companion to NativeLegacyDisplay. The board
// worker owns the linear pipe, the two pinned mappings and the producer fence.
// See UniXNU-sheng package/{LegacyDisplayProbe,ShengExternalDisplay}.cpp.
#include "GaokunDpDesktop.h"
#include "GaokunDpNativeProperties.h"
#ifndef GK_DP_PROPERTY_TEST
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/OSKextLib.h>
#include "NativeLegacyRequest.h"
#include "NativeHalfCodes.h"
#include "OriginalLegacyFramebufferABI.h"
#endif

extern "C" {
void flush_dcache64(addr64_t addr, unsigned count, int phys);
bool gaokun_desktop_live(void);
bool native_adreno_fences(uint32_t *, uint32_t *);
IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
uint64_t native_legacy_surface_width(OSObject *);
uint64_t native_legacy_surface_height(OSObject *);
uint64_t native_legacy_surface_stride(OSObject *);
uint32_t native_legacy_surface_format(OSObject *);
uint32_t native_legacy_surface_planes(OSObject *);
void native_legacy_vsync_notify(void *,uint64_t,uint64_t,uint64_t);
void native_legacy_hotplug_notify(void *,uint64_t);
bool native_legacy_set_refresh_properties(void *);
IOReturn native_legacy_relbufinfo_notify_dispatch(void *,uint32_t,uint64_t,uint64_t);
__attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
}

namespace {
using namespace GaokunDp;
struct DesktopState {
    DpDesktop *session;
    OSDictionary *properties;
    DpDisplayMode mode;
    uint32_t timing;
    uint32_t dpi;
    char uuid[37];
};
static DesktopState staged{};
static constexpr const char *displayKeys[] = {
    "IOMFBUUID","NativeDisplayEDID","DisplayAttributes","Transport","ColorElements",
    "TimingElements","IOMFBMaxSrcPixels","IOMFBScalingLimits","IOMFBNumLayers"
};
static uint8_t *extHalfTable() {
    static uint8_t *table = nullptr;
    if (table) return table;
    auto *made = static_cast<uint8_t *>(IOMalloc(32768));
    if (!made) return nullptr;
    // Same source as NativeLegacyDisplay and the internal scanout. Applying
    // an sRGB curve again to fb-half=2 turns mid-grey 128 into 188.
    unsigned mode = 1;
    PE_parse_boot_argn("fb-half", &mode, sizeof(mode));
    const uint16_t *thresholds = mode == 2 ? native_half::kEncoded : native_half::kLinear;
    unsigned code = 0;
    for (unsigned bits = 0; bits < 32768; ++bits) {
        while (code < 255 && bits >= thresholds[code]) ++code;
        made[bits] = (bits >= 0x7c00) ? (bits == 0x7c00 ? 255 : 0) : uint8_t(code);
    }
    if (!__sync_bool_compare_and_swap(&table, static_cast<uint8_t *>(nullptr), made))
        IOFree(made, 32768);
    return table;
}
static inline bool extIsBgra(uint32_t fmt, uint32_t planes) {
    return (fmt == GaokunDp::kDpPixelFormatBgra8888 && planes == 0) ||
           (fmt == 0x26424741u && planes <= 1); // '&BGA'
}
static inline bool extIsHalf(uint32_t fmt, uint32_t planes) {
    return fmt == 0x52476841u && planes == 0; // 'RGhA'
}
static bool setElement(OSObject *element,uint64_t id,uint32_t score) {
    // Constants checked against the pinned GopFramebuffer during staging.
    auto *base=reinterpret_cast<uint8_t *>(element);
    memcpy(base+kDpIoavElementIdOffset,&id,sizeof(id));
    memcpy(base+kDpIoavElementScoreOffset,&score,sizeof(score));
    return true;
}
}

// No inner-panel singleton, built-in display parameters or inherited GOP
// presenter. All calls after first attach are made on this service's gate.
class GaokunExternalDisplay final : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(GaokunExternalDisplay)
    uint32_t width=0,height=0,timing=0,dpi=0,epoch=0;
    uint64_t interval=0,lastFrame=0,latchedAfter=0;
    GaokunDp::DpDesktop *session=nullptr;
    const OriginalLegacySwapRequest *inFlight=nullptr;
    const OriginalLegacySwapRequest *validated[8]{};
    struct CachedMap {
        IOMemoryDescriptor *desc = nullptr;
        IOMemoryMap *view = nullptr;
        uint32_t lastUse = 0;
    };
    CachedMap mapCache[4]{};
    uint32_t mapUseClock = 0;
    bool online=false,submitting=false;
    const OriginalLegacySwapRequest *producerRequest = nullptr;
    uint32_t producerTarget = 0, queryMisses = 0;
    bool producerDone(const OriginalLegacySwapRequest *request) {
        if (!gaokun_desktop_live()) return true;  // boot CPU surfaces
        uint32_t issued = 0, done = 0;
        // Read the WC fence without reserving the internal panel's scan.
        // On contention defer to the next vblank instead of spinning in IOKit.
        if (!native_adreno_fences(&issued, &done)) {
            if (++queryMisses == 60u)
                IOLog("GK3DP-EXT: GPU fence unavailable for 60 polls, deferring copy\n");
            return false;
        }
        queryMisses = 0;
        if (request != producerRequest) {
            producerTarget = issued;
            producerRequest = request;
        }
        return int32_t(done - producerTarget) >= 0;
    }
    char uuid[37]{};

    void clearMapCache() {
        for (auto &c : mapCache) {
            OSSafeReleaseNULL(c.view);
            OSSafeReleaseNULL(c.desc);
            c.lastUse = 0;
        }
    }
    IOMemoryMap *cachedViewFor(IOMemoryDescriptor *desc) {
        if (!desc) return nullptr;
        ++mapUseClock;
        for (auto &c : mapCache) {
            if (c.desc == desc && c.view) {
                c.lastUse = mapUseClock;
                return c.view;
            }
        }
        auto *view = desc->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (!view || !view->getVirtualAddress()) {
            OSSafeReleaseNULL(view);
            return nullptr;
        }
        unsigned victim = 0;
        for (unsigned i = 1; i < 4; ++i) {
            if (!mapCache[i].view) { victim = i; break; }
            if (mapCache[i].lastUse < mapCache[victim].lastUse) victim = i;
        }
        OSSafeReleaseNULL(mapCache[victim].view);
        OSSafeReleaseNULL(mapCache[victim].desc);
        desc->retain();
        mapCache[victim].desc = desc;
        mapCache[victim].view = view;
        mapCache[victim].lastUse = mapUseClock;
        return view;
    }

    void rememberValidated(const OriginalLegacySwapRequest *r) {
        if (!r) return;
        for (auto &e : validated) if (e == r) return;
        for (auto &e : validated) if (!e) { e = r; return; }
        validated[0] = r;
    }
    bool isValidated(const OriginalLegacySwapRequest *r) const {
        if (!r) return false;
        for (auto e : validated) if (e == r) return true;
        return false;
    }
    void forgetValidated(const OriginalLegacySwapRequest *r) {
        if (producerRequest == r) producerRequest = nullptr;
        for (auto &e : validated) if (e == r) e = nullptr;
    }
    static OSObject *layer0Surface(const OriginalLegacySwapRequest *request) {
        if (!request) return nullptr;
        OSObject *s = nullptr;
        memcpy(&s, reinterpret_cast<const uint8_t *>(request) + kRequestSurfaces, sizeof(s));
        return (s && s->metaCast("IOSurface")) ? s : nullptr;
    }
    IOService *childDisplay=nullptr;

    static void attachChildDisplayThread(void *ctx, wait_result_t) {
        auto *self=static_cast<GaokunExternalDisplay *>(ctx);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *obj=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)
            ? OSMetaClass::allocClassWithName("IODisplay") : nullptr;
        IOService *disp=OSDynamicCast(IOService,obj);
        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));
        bool attached=false;
        if (disp && edid && edid->getLength()>=128u && disp->init()) {
            const uint8_t *b=static_cast<const uint8_t *>(edid->getBytesNoCopy());
            disp->setProperty("IODisplayEDID",edid);
            disp->setProperty("DisplayVendorID",
                              static_cast<unsigned long long>((b[8]<<8)|b[9]),32);
            disp->setProperty("DisplayProductID",
                              static_cast<unsigned long long>(b[10]|(b[11]<<8)),32);
            disp->setName("ExternalDisplay");
            attached=disp->attach(self);
            if (attached) {
                disp->retain();
                self->childDisplay=disp;
            }
        }
        OSSafeReleaseNULL(obj);
        self->release();
        thread_terminate(current_thread());
    }

    OSObject *surfaceOf(const OriginalLegacySwapRequest *request, bool logReject = false) const {
        if (!request) return nullptr;
        const auto *p=reinterpret_cast<const uint8_t *>(request);
        auto word=[p](unsigned off){ uint32_t n=0;memcpy(&n,p+off,4);return n; };
        OSObject *layers[4]={};
        memcpy(layers,p+kRequestSurfaces,sizeof(layers));
        auto *surface=layers[0];
        if (!surface || layers[1] || layers[2] || layers[3] || !surface->metaCast("IOSurface") ||
            !native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8)) ||
            word(kRequestDims)!=width || word(kRequestDims+4)!=height ||
            word(kRequestOptions) || word(kRequestOptions+4) || word(kRequestOptions+8)) {
            if (logReject) {
                static uint32_t rej1 = 0;
                if (++rej1 <= 6) IOLog("GK3DP-EXT: rej-geom surf=%d dims=%ux%u want=%ux%u masks=%x/%x/%x opts=%x/%x/%x\n",
                    surface?1:0, word(kRequestDims), word(kRequestDims+4), width, height,
                    word(kRequestMasks), word(kRequestMasks+4), word(kRequestMasks+8),
                    word(kRequestOptions), word(kRequestOptions+4), word(kRequestOptions+8));
            }
            return nullptr;
        }
        const unsigned rects[]={kRequestRect0,kRequestRect1};
        for (auto off:rects) if (word(off) || word(off+4) ||
            word(off+8)!=width || word(off+12)!=height) return nullptr;
        const uint32_t fmt = native_legacy_surface_format(surface);
        const uint32_t planes = native_legacy_surface_planes(surface);
        const bool isHalf = extIsHalf(fmt, planes);
        const bool isBgra = extIsBgra(fmt, planes);
        if ((!isBgra && !isHalf) ||
            native_legacy_surface_width(surface)<width ||
            native_legacy_surface_height(surface)<height) {
            if (logReject) {
                static uint32_t rej2 = 0;
                if (++rej2 <= 6) IOLog("GK3DP-EXT: rej-fmt fmt=0x%x planes=%u sw=%llu sh=%llu\n",
                    fmt, planes, native_legacy_surface_width(surface), native_legacy_surface_height(surface));
            }
            return nullptr;
        }
        auto *mem=native_legacy_surface_descriptor(surface);
        const auto pitch=native_legacy_surface_stride(surface);
        const uint64_t bpp = isHalf ? 8u : 4u;
        if (!mem || pitch>UINT32_MAX || pitch<width*bpp || (pitch&(bpp-1u)) ||
            pitch*(height-1u)+width*bpp>mem->getLength()) {
            if (logReject) {
                static uint32_t rej3 = 0;
                if (++rej3 <= 6) IOLog("GK3DP-EXT: rej-mem fmt=0x%x pitch=%llu len=%llu\n",
                    fmt, pitch, mem?uint64_t(mem->getLength()):0ull);
            }
            return nullptr;
        }
        return surface;
    }
    void drain() {
        online=false;epoch=0;inFlight=nullptr;producerRequest=nullptr;queryMisses=0;
        for (auto &e : validated) e = nullptr;
        clearMapCache();
        // Never report a cancelled frame as shown.
        for (unsigned i=0;i<64;++i) {
            const auto *r=pendingSwapRequest();
            if (!r || !activateOnlyPendingSwap(r)) break;
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
    }
public:
    bool sameSink(const DesktopState &s) const {
        return !online && !pendingSwapRequest() && !strcmp(s.uuid,uuid) &&
            width==s.mode.width && height==s.mode.height && timing==s.timing &&
            s.session==session;
    }
    bool isMainDisplay() override {return false;}
    bool startHardware() override {
        if (!staged.session || !staged.properties || !staged.mode.refreshMilliHz) return false;
        session=staged.session; width=staged.mode.width;height=staged.mode.height;
        timing=staged.timing;dpi=staged.dpi;
        memcpy(uuid,staged.uuid,sizeof(uuid));
        online=false;submitting=false;epoch=0;inFlight=nullptr;lastFrame=0;childDisplay=nullptr;
        nanoseconds_to_absolutetime(1000000000000ull/staged.mode.refreshMilliHz,&interval);
        installBootDimensions(width,height);
        setProperty("DisplayWidth",width,32);
        setProperty("DisplayHeight",height,32);
        setProperty("DPTimingModeId",timing,32);
        if (!installDefaultSurface(width,height) || !setProperty("external",kOSBooleanTrue)) return false;
        for (const char *key:displayKeys) {
            auto *item=staged.properties->getObject(key);
            if (!item || !setProperty(key,item)) return false;
        }
        native_legacy_hotplug_notify(this,0);
        retain();
        thread_t th=nullptr;
        if (kernel_thread_start(&GaokunExternalDisplay::attachChildDisplayThread,this,&th)==KERN_SUCCESS && th)
            thread_deallocate(th);
        else
            release();
        return true;
    }
    bool start(IOService *parent) override {
        if (!IOMobileFramebufferLegacy::start(parent)) return false;
        if (!session || !getWorkLoop()) {IOMobileFramebufferLegacy::stop(parent);return false;}
        // Match NativeLegacyDisplay::announcePoweredByFirmware(): word 0 is powered=1.
        OriginalLegacyStateRequest state={1,0,0,1,1,{}};
        applyStateRequest(&state,false);
        PMinit();
        parent->joinPMtree(this);
        static IOPMPowerState states[2] = {
            {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
        };
        if (registerPowerDriver(this, states, 2) == kIOReturnSuccess) {
            changePowerStateToPriv(1);
        }
        return true;
    }
    void stop(IOService *parent) override {
        if (childDisplay) {
            childDisplay->detach(this);
            OSSafeReleaseNULL(childDisplay);
        }
        drain();session=nullptr;
        IOMobileFramebufferLegacy::stop(parent);
    }
    void signal(bool plugged) {
        if (plugged==online || !session) return;
        if (plugged) {
            epoch=session->token();
            if (!epoch) return;
            online=true;lastFrame=0;
            native_legacy_set_refresh_properties(this);
        } else drain();
        native_legacy_hotplug_notify(this,plugged?1:0);
    }
    bool validateSwap(const OriginalLegacySwapRequest *r) override {
        const bool ok = online && session && epoch==session->token() && surfaceOf(r, true);
        if (ok) rememberValidated(r);
        return ok;
    }
    void kickSwapQueue() override {
        static uint32_t kicks = 0;
        const auto *r=pendingSwapRequest();
        if (r && ++kicks <= 5) {
            IOLog("GK3DP-EXT: kick #%u sub=%u inF=%d on=%u val=%u tok=%u/%u\n",
                  kicks, unsigned(submitting), inFlight?1:0, unsigned(online),
                  unsigned(isValidated(r)), epoch, session?session->token():0u);
        }
        if (submitting || inFlight || !online || !session || epoch!=session->token()) return;
        if (!r || !isValidated(r)) return;
        auto *s=layer0Surface(r);
        if (!s || !session->ready(s)) {
            static uint32_t skip = 0;
            if (++skip <= 5) IOLog("GK3DP-EXT: kick-skip s=%d ready=%u\n", s?1:0, (s && session)?unsigned(session->ready(s)):0u);
            return;
        }
        if (!producerDone(r)) return;
        // The captured target is consumed even on map or copy failure.
        // A retry may reuse the request address for a different submission.
        producerRequest=nullptr;
        submitting=true;
        const uint32_t fmt=native_legacy_surface_format(s);
        const uint32_t planes=native_legacy_surface_planes(s);
        const bool isHalf=extIsHalf(fmt,planes);
        auto *descriptor=native_legacy_surface_descriptor(s);
        // Reuse cached cacheable mappings for WindowServer's 3 swap surfaces to
        // avoid 60x/sec 16.6 MB kernel VM map/unmap TLB shootdowns across all cores.
        auto *view=cachedViewFor(descriptor);
        bool ok = false;
        if (view && view->getVirtualAddress()) {
            const auto *va = reinterpret_cast<const uint8_t *>(view->getVirtualAddress());
            const auto stride = uint32_t(native_legacy_surface_stride(s));
            const auto len = view->getLength();
            flush_dcache64(static_cast<addr64_t>(view->getVirtualAddress()), static_cast<unsigned>(len), 0);
            const auto now = mach_absolute_time();
            ok = isHalf
                ? session->presentHalf(epoch, s, stride, va, len, now, extHalfTable())
                : session->present(epoch, s, stride, va, len, now);
            if (ok) {
                inFlight=r;
                latchedAfter=mach_absolute_time();
                static uint32_t presented = 0;
                if (++presented <= 5) {
                    IOLog("GK3DP-EXT: presented #%u fmt=0x%x half=%u stride=%u\n",
                          presented, fmt, unsigned(isHalf), stride);
                }
            } else {
                static uint32_t pf = 0;
                if (++pf <= 5) {
                    IOLog("GK3DP-EXT: present-fail fmt=0x%x half=%u stride=%u len=%llu\n",
                          fmt, unsigned(isHalf), stride, uint64_t(len));
                }
            }
        } else {
            static uint32_t mf = 0;
            if (++mf <= 5) IOLog("GK3DP-EXT: map-fail desc=%d view=%d\n", descriptor?1:0, view?1:0);
        }
        submitting=false;
    }
    bool frame(uint32_t token,uint64_t abs,uint64_t cont) {
        if (!online || !token || token!=epoch || !session || token!=session->token() ||
            abs<=lastFrame || (inFlight && abs<=latchedAfter)) return false;
        if (!session->frame(token,abs)) return false;
        static uint32_t frames = 0;
        if (++frames <= 3) IOLog("GK3DP-EXT: frame #%u inF=%d\n", frames, inFlight?1:0);
        lastFrame=abs;
        if (inFlight) {
            const auto *done = inFlight;
            if (!activateOnlyPendingSwap(done)) return false;
            inFlight=nullptr;
            forgetValidated(done);
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        native_legacy_vsync_notify(this,abs,cont,interval);
        kickSwapQueue();
        return true;
    }
    bool cancelSwapsAfterTimeout() override {
        IOLog("GK3DP-EXT: cancelSwapsAfterTimeout online=%u inFlight=%d\n", unsigned(online), inFlight?1:0);
        const bool connected=online;
        drain();
        if (connected) native_legacy_hotplug_notify(this,0);
        return true;
    }
    IOReturn collectCompletionReports(uint32_t swap,void *,uint32_t *,uint32_t) override {
        if (!online || !lastFrame || !swap) return kIOReturnUnsupported;
        return native_legacy_relbufinfo_notify_dispatch(this,swap,lastFrame,lastFrame);
    }
    IOReturn setDigitalOutMode(uint32_t color,uint32_t tid) override {
        return color==GaokunDp::kExtColorId && timing==tid?kIOReturnSuccess:kIOReturnUnsupported;
    }
    IOReturn getDotPitch(uint32_t *p) override {
        if (!p) return kIOReturnBadArgument;
        *p=dpi;return kIOReturnSuccess;
    }
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if (!words || !interval || !IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed)) return false;
        words[0]=(1000ull<<32)/staged.mode.refreshMilliHz;words[1]=interval;
        if (fixed) {words[2]=words[0];words[3]=words[1];}
        return true;
    }
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *,uint32_t *mask) override {
        if (count) *count=0;
        if (mask) *mask=0;
        return kIOReturnUnsupported;
    }
    bool finfoSupportIOSharedQueue() override {return false;}
    IOReturn setFrameInfoNotificationState(void *,bool enable) override {
        return enable?kIOReturnUnsupported:kIOReturnSuccess;
    }
    IOReturn doSwapInfoNotify(void *,const void *) override {return kIOReturnUnsupported;}
    IOReturn setNotifyTagMaskGated(uint32_t,void *,uint32_t) override {return kIOReturnUnsupported;}
    IOReturn factoryPortal(void *,task_t) override {return kIOReturnUnsupported;}
    IOReturn executeFactoryConfigurations() override {return kIOReturnUnsupported;}
    IOReturn notifyCrcReady(uint32_t) override {return kIOReturnUnsupported;}
    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}
    IOReturn setGammaTable(void *) override {return kIOReturnUnsupported;}
    IOReturn setColorRemapMode(uint32_t v) override {return v?kIOReturnUnsupported:kIOReturnSuccess;}
    IOReturn getColorRemapMode(uint32_t *v) override {
        if (!v) return kIOReturnBadArgument;
        *v=0;return kIOReturnSuccess;
    }
    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return kIOReturnSuccess;}
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override {native_legacy_backend_guard(n,this,__builtin_return_address(0));}
    NATIVE_LEGACY_LEAVES(LEAF)
#undef LEAF
};
OSDefineMetaClassAndStructors(GaokunExternalDisplay,IOMobileFramebufferLegacy)

extern "C" IOService *gaokun_external_display_allocate(void) {
    return new GaokunExternalDisplay;
}

namespace {
static GaokunExternalDisplay *external;
static IOService *externalNub;
static bool stage(void *,const DpModeList &list,const DpTimingElement *els,
                  uint8_t count,const char *uuid,const DpEdidReadResult *edid) {
    if (!edid || !els || !uuid || !count || !list.modes[0].refreshMilliHz) {
        IOLog("GK3DP-EXT: stage bad args count=%u\n", unsigned(count));
        return false;
    }
    // dpBuildModeList() may append CTA-861 SVD modes from edid.raw even when
    // DpDesktop::connect() requested a single programmed mode. Filter down to
    // the single active mode so WindowServer only sees the programmed timing.
    unsigned pick = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (els[i].score == kExtActiveScore) { pick = i; break; }
    }
    DpModeList oneList{};
    oneList.modes[0] = list.modes[pick];
    oneList.count = 1;
    oneList.preferredIndex = 0;
    DpTimingElement oneEl = els[pick];
    oneEl.timingId = kExtTimingBase;
    oneEl.score = kExtActiveScore;

    DesktopState next{};
    next.session=staged.session;
    next.mode=oneList.modes[0];next.timing=oneEl.timingId;
    memcpy(next.uuid,uuid,sizeof(next.uuid));
    const uint32_t cm=edid->info.widthCm;
    next.dpi=cm?(uint32_t(next.mode.width)*254u+cm*50u)/(cm*100u):96u;
    if (external) {
        // Keep registration stable across cable bounce. A new sink needs a
        // complete mode/property replacement, not a partial live update.
        if (!external->sameSink(next) || next.mode.refreshMilliHz!=staged.mode.refreshMilliHz)
            return false;
        auto *old=OSDynamicCast(OSData,external->getProperty("NativeDisplayEDID"));
        const size_t bytes=size_t(edid->blocksRead)*kEdidBlockBytes;
        return old && bytes && bytes<=sizeof(edid->raw) && old->getLength()==bytes &&
            !memcmp(old->getBytesNoCopy(),edid->raw,bytes);
    }
    next.properties=dpNativeProperties(oneList,&oneEl,1,uuid,*edid,setElement);
    if (!next.properties) {
        IOLog("GK3DP-EXT: stage dpNativeProperties failed blocks=%u decl=%u valid=%u count=%u\n",
              unsigned(edid->blocksRead), unsigned(edid->raw[126]), unsigned(edid->info.valid), unsigned(count));
        return false;
    }
    OSSafeReleaseNULL(staged.properties);
    staged=next;
    IOLog("GK3DP-EXT: stage ok %ux%u@%umHz (from %u modes)\n",
          unsigned(next.mode.width), unsigned(next.mode.height),
          unsigned(next.mode.refreshMilliHz), unsigned(count));
    return true;
}
static bool publish(void *,bool add) {
    // The service is retained for the lifetime of this boot. DpExtProvider
    // treats false as a failed withdrawal and would abort shutdown; ack the
    // request instead (node/service removal is handled by driver teardown).
    if (!add) return true;
    if (external) return external->sameSink(staged);
    if (!staged.properties || !staged.session || !staged.session->token()) return false;
    IOService *parent=IOService::getResourceService();
    if (!parent) return false;
    // If publishing early during boot (before WindowServer), wait for IOSurfaceRoot
    // so IOMobileFramebufferLegacy::installDefaultSurface() succeeds cleanly.
    if (OSDictionary *m = IOService::nameMatching("IOSurfaceRoot")) {
        IOService *sr = IOService::waitForMatchingService(m, 10000000000ULL);
        OSSafeReleaseNULL(sr);
        m->release();
    }
    IORegistryEntry *duplicate=IORegistryEntry::fromPath("/arm-io/dispext0",gIODTPlane);
    if (duplicate) {duplicate->release();return false;}
    IORegistryEntry *arm=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
    if (!arm) return false;
    IOService *nub=new IOService;
    auto *fb=new GaokunExternalDisplay;
    const char type[]="ext-display-subsystem";
    OSData *kind=OSData::withBytes(type,sizeof(type));
    bool attached=false,running=false,linked=false,child=false,ok=false;
    do {
        if (!kind || !nub || !fb || !nub->init() || !fb->init()) break;
        nub->setName("GaokunExternalFramebuffer");
        if (!nub->setProperty("device_type",kind) || !nub->setProperty("external",kOSBooleanTrue)) break;
        if (!(attached=nub->attach(parent)) || !(running=nub->start(parent))) break;
        nub->setName("dispext0",gIODTPlane);
        if (!(linked=nub->attachToParent(arm,gIODTPlane))) break;
        SInt32 score=0;
        if (fb->probe(nub,&score)!=fb) { IOLog("GK3DP-EXT: publish probe failed\n"); break; }
        if (!(child=fb->attach(nub))) { IOLog("GK3DP-EXT: publish attach failed\n"); break; }
        if (!fb->start(nub)) { IOLog("GK3DP-EXT: publish start failed\n"); break; }
        externalNub=nub;external=fb;
        ok=true;
        IOLog("GK3DP-EXT: publish ok dispext0\n");
    } while(false);
    if (!ok) {
        if (child) fb->detach(nub);
        if (linked) nub->detachFromParent(arm,gIODTPlane);
        if (running) nub->stop(parent);
        if (attached) nub->detach(parent);
        OSSafeReleaseNULL(fb);
        OSSafeReleaseNULL(nub);
    }
    OSSafeReleaseNULL(kind);
    arm->release();
    return ok;
}
static void notify(void *,bool connected) {
    if (external) external->signal(connected);
}
struct Action {
    enum Kind {Connect,Frame,Stop,Finish} kind;
    const NativeDesktopInput *input;
    uint32_t token;
    uint64_t abs,cont;
    bool result;
};
static IOReturn action(OSObject *,void *arg,void *,void *,void *) {
    auto &a=*static_cast<Action *>(arg);
    auto *session=staged.session;
    if (!session) return kIOReturnNotReady;
    switch (a.kind) {
        case Action::Connect: {
            const auto &in=*a.input;
            a.result=session->connect(*in.edid,in.index,in.front,in.back,in.ctx,in.sync,in.allowSingleSlot);
            OSSafeReleaseNULL(staged.properties);
            break;
        }
        case Action::Frame:
            a.result=external && external->frame(a.token,a.abs,a.cont);
            break;
        case Action::Stop:
            a.result=session->stopFetch();
            break;
        case Action::Finish:
            a.result=session->finishDisconnect();
            break;
    }
    return kIOReturnSuccess;
}
static bool dispatch(Action &a) {
    if (!external) return action(nullptr,&a,nullptr,nullptr,nullptr)==kIOReturnSuccess && a.result;
    auto *loop=external->getWorkLoop();
    return loop && loop->runAction(action,external,&a)==kIOReturnSuccess && a.result;
}
} // namespace

namespace GaokunDp {
DesktopHooks nativeDesktopHooks(void *ctx,bool (*ready)(void *,void *)) {
    return {ctx,stage,publish,notify,ready};
}
bool nativeDesktopConnect(DpDesktop &d,const NativeDesktopInput &input) {
    if (!input.edid || (staged.session && staged.session!=&d)) return false;
    staged.session=&d;
    Action a{Action::Connect,&input,0,0,0,false};
    const bool ok=dispatch(a);
    if (!ok && !external && !d.blocked()) staged.session=nullptr;
    return ok;
}
bool nativeDesktopFrame(uint32_t token,uint64_t abs,uint64_t cont) {
    Action a{Action::Frame,nullptr,token,abs,cont,false};return dispatch(a);
}
bool nativeDesktopStopFetch() {
    Action a{Action::Stop,nullptr,0,0,0,false};return dispatch(a);
}
bool nativeDesktopFinishDisconnect() {
    Action a{Action::Finish,nullptr,0,0,0,false};return dispatch(a);
}
} // namespace GaokunDp
