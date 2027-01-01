// SPDX-License-Identifier: BSD-2-Clause-Patent
// Persistent external connector, published offline just after NativeLegacyDisplay. The board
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
void gaokun_dp_reserve_scanout(void);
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
// One physical display service for the shared C0/C1 hardware path. Its
// connector identity survives unplug; use EDID only to identify the sink.
static DpDesktop *desktop;
static bool connectorUuid(char (&out)[37]) {
    return dpFormatDisplayUuid(out,"GKN",8280u,0u,"gaokun3-dp-connector");
}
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
    uint32_t width=0,height=0,timing=0,dpi=0,epoch=0,refreshMilliHz=60000;
    DesktopTimings timings{};
    bool changing=false,attachingChild=false;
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

    bool publishLimits() {
        // The service is visible to WindowServer before we know a sink.
        // No EDID, online state or live timing is invented here.
        auto *limits=OSDictionary::withCapacity(5);
        auto *scale=OSDictionary::withCapacity(2);
        auto *layers=OSDictionary::withCapacity(1);
        auto *transport=OSDictionary::withCapacity(2);
        auto put=[](OSDictionary *d,const char *key,OSObject *v) {
            if (!v) return false;
            const bool ok=d && d->setObject(key,v);
            v->release();
            return ok;
        };
        auto num=[&](OSDictionary *d,const char *key,unsigned value) {
            return put(d,key,OSNumber::withNumber(value,32));
        };
        const bool ok=num(limits,"MaxSrcBufferWidth",2560u) &&
            num(limits,"MaxSrcBufferHeight",1440u) && num(limits,"MaxSrcRectWidth",2560u) &&
            num(limits,"MaxSrcRectTotal",0) && num(limits,"IOMFBMaxCompressedSizeInBytes",0) &&
            num(scale,"RGBLayer_MinScaleFraction",1) && num(scale,"RGBLayer_MaxScale",1) &&
            num(layers,"MaxNumLayers",1) &&
            put(transport,"Upstream",OSString::withCString("DisplayPort")) &&
            put(transport,"Downstream",OSString::withCString("DisplayPort")) &&
            setProperty("IOMFBNumLayers",layers) && setProperty("IOMFBMaxSrcPixels",limits) &&
            setProperty("Transport",transport) && setProperty("IOMFBScalingLimits",scale);
        OSSafeReleaseNULL(transport); OSSafeReleaseNULL(layers);
        OSSafeReleaseNULL(scale); OSSafeReleaseNULL(limits);
        return ok;
    }
    void applyGeometry(const DpDisplayMode &m,uint32_t id) {
        width=m.width; height=m.height; timing=id; refreshMilliHz=m.refreshMilliHz;
        nanoseconds_to_absolutetime(1000000000000ull/refreshMilliHz,&interval);
        installBootDimensions(width,height);
        setProperty("DisplayWidth",width,32);
        setProperty("DisplayHeight",height,32);
        setProperty("DPTimingModeId",timing,32);
        activity.width=width; activity.height=height; activity.timing=timing;
    }
    void announcePower(bool on) {
        const uint32_t v=on?1u:0u;
        OriginalLegacyStateRequest req={0,v,0,v,1,{}};
        applyStateRequest(&req,false);
    }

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
    GaokunDp::DesktopActivity activity{};
    IOService *childDisplay=nullptr;

    void updateChild(IOService *disp) {
        OSData *edid=OSDynamicCast(OSData,getProperty("NativeDisplayEDID"));
        if (!disp || !edid || edid->getLength()<128u) return;
        const auto *b=static_cast<const uint8_t *>(edid->getBytesNoCopy());
        disp->setProperty("IODisplayEDID",edid);
        disp->setProperty("DisplayVendorID",static_cast<unsigned long long>((b[8]<<8)|b[9]),32);
        disp->setProperty("DisplayProductID",static_cast<unsigned long long>(b[10]|(b[11]<<8)),32);
    }
    static IOReturn finishChild(OSObject *owner,void *arg,void *,void *,void *) {
        auto *self=static_cast<GaokunExternalDisplay *>(owner);
        auto *disp=static_cast<IOService *>(arg);
        self->attachingChild=false;
        if (disp && self->online && !self->childDisplay) {
            self->updateChild(disp);
            if (disp->attach(self)) {
                disp->retain();
                self->childDisplay=disp;
            }
        }
        return kIOReturnSuccess;
    }
    static void attachChildDisplayThread(void *ctx, wait_result_t) {
        auto *self=static_cast<GaokunExternalDisplay *>(ctx);
        const OSReturn loaded=OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
        OSObject *obj=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)
            ? OSMetaClass::allocClassWithName("IODisplay") : nullptr;
        IOService *disp=OSDynamicCast(IOService,obj);
        if (disp && disp->init()) disp->setName("ExternalDisplay");
        else disp=nullptr;
        if (auto *loop=self->getWorkLoop())
            loop->runAction(&GaokunExternalDisplay::finishChild,self,disp);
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
    bool retireOldGeometry() {
        // Do not report cancelled swaps as presented. No old dimensions may
        // survive into the next timing, including an unmapped producer fence.
        if (session && session->pending()) {
            session->cancelPendingSwap(); ++activity.cancelled;
        }
        inFlight=nullptr;producerRequest=nullptr;queryMisses=0;
        for (auto &e : validated) e = nullptr;
        clearMapCache();
        for (unsigned i=0;i<64;++i) {
            const auto *r=pendingSwapRequest();
            if (!r) return true;
            if (!activateOnlyPendingSwap(r)) return false;
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        return !pendingSwapRequest();
    }
    void drain() {
        online=false;epoch=0;
        (void)retireOldGeometry();
    }
public:
    bool stageSink(DpDesktop *d,OSDictionary *props,const DesktopTimings &ids,
                   const DpDisplayMode &first,uint32_t dots) {
        if (!props || !d || online || changing || pendingSwapRequest() ||
            !ids.count || !first.refreshMilliHz) return false;
        for (const char *key:displayKeys) if (!props->getObject(key)) return false;
        for (const char *key:displayKeys)
            if (!setProperty(key,props->getObject(key))) return false;
        session=d;timings=ids;dpi=dots;
        applyGeometry(first,kExtTimingBase);
        return true;
    }
    bool isMainDisplay() override {return false;}
    bool startHardware() override {
        // Reserve the largest supported default surface once, never swap out
        // family-owned memory while a client might still hold a reference.
        width=2560; height=1440; timing=kExtTimingBase; dpi=96;
        nanoseconds_to_absolutetime(1000000000ull/60u,&interval);
        installBootDimensions(width,height);
        if (!installDefaultSurface(width,height) || !connectorUuid(uuid) ||
            !setProperty("IOMFBUUID",uuid) || !setProperty("external",kOSBooleanTrue) ||
            !publishLimits()) return false;
        native_legacy_hotplug_notify(this,0);
        return true;
    }
    bool start(IOService *parent) override {
        if (!IOMobileFramebufferLegacy::start(parent)) return false;
        if (!getWorkLoop()) {IOMobileFramebufferLegacy::stop(parent);return false;}
        announcePower(true);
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
            activity={};
            activity.notifications=1;
            activity.width=width; activity.height=height; activity.timing=timing;
            online=true;lastFrame=0;
            native_legacy_set_refresh_properties(this);
            announcePower(true);
            if (childDisplay) updateChild(childDisplay);
            else if (!attachingChild) {
                attachingChild=true;
                retain();
                thread_t th=nullptr;
                if (kernel_thread_start(&GaokunExternalDisplay::attachChildDisplayThread,this,&th)==KERN_SUCCESS && th)
                    thread_deallocate(th);
                else {attachingChild=false;release();}
            }
        } else {drain(); announcePower(false);}
        native_legacy_hotplug_notify(this,plugged?1:0);
    }
    bool validateSwap(const OriginalLegacySwapRequest *r) override {
        const bool ok = online && !changing && session && epoch==session->token() && surfaceOf(r, true);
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
        if (changing || submitting || inFlight || !online || !session || epoch!=session->token()) return;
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
                ++activity.submitted;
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
    GaokunDp::DesktopActivity snapshot() const { return activity; }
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
            ++activity.completed;
            forgetValidated(done);
            IOMobileFramebufferLegacy::completeCurrentSwap();
        }
        // A first publication may race WindowServer matching this framebuffer.
        // Retry only the connected notification; never synthesize an unplug.
        if (activity.retry(inFlight || pendingSwapRequest() || submitting)) {
            ++activity.notifications;
            IOLog("GK3DP-EXT: replay online token=%u tick=%u\n",token,activity.ticks);
            native_legacy_hotplug_notify(this,1);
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
    struct TimingRequest {uint32_t color,tid;};
    static IOReturn selectGated(OSObject *owner,void *arg,void *,void *,void *) {
        auto *self=static_cast<GaokunExternalDisplay *>(owner);
        const auto &r=*static_cast<TimingRequest *>(arg);
        return self->selectTiming(r.color,r.tid);
    }
    IOReturn selectTiming(uint32_t color,uint32_t tid) {
        if (!online || !session || !epoch || epoch!=session->token()) return kIOReturnNotReady;
        uint8_t idx=0;
        if (color!=kExtColorId || !timings.find(tid,idx)) return kIOReturnBadArgument;
        if (changing || submitting) return kIOReturnBusy;
        if (timing==tid) return kIOReturnSuccess;
        DpDisplayMode next{};
        if (!session->canRetime(idx) || !session->mode(idx,next))
            return kIOReturnUnsupported;
        changing=true;
        const auto rc=retireOldGeometry() ? session->retime(idx) : RetimeResult::Busy;
        if (rc==RetimeResult::Ok) {
            applyGeometry(next,tid);
            ++activity.switches;
            lastFrame=0;
            native_legacy_set_refresh_properties(this);
        } else ++activity.failures;
        IOLog("GK3DP-R42: timing requested=%u result=%u active=%ux%u id=%u\n",
              tid,unsigned(rc),width,height,timing);
        changing=false;
        if (rc==RetimeResult::Lost) signal(false);
        return rc==RetimeResult::Ok ? kIOReturnSuccess :
               rc==RetimeResult::Busy ? kIOReturnBusy : kIOReturnIOError;
    }
    IOReturn setDigitalOutMode(uint32_t color,uint32_t tid) override {
        auto *loop=getWorkLoop();
        if (!loop) return kIOReturnNotReady;
        TimingRequest request{color,tid};
        return loop->runAction(&GaokunExternalDisplay::selectGated,this,&request);
    }
    IOReturn getDotPitch(uint32_t *p) override {
        if (!p) return kIOReturnBadArgument;
        *p=dpi;return kIOReturnSuccess;
    }
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if (!words || !interval || !IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed)) return false;
        words[0]=(1000ull<<32)/refreshMilliHz;words[1]=interval;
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
    DesktopTimings ids{};
    if (!external || !desktop || !edid || !uuid ||
        !ids.choose(list,els,count,desktop->dynamic())) return false;
    DpModeList supported{};
    DpTimingElement entries[2]{};
    supported.count=ids.count;
    for (uint8_t i=0;i<ids.count;++i) {
        supported.modes[i]=list.modes[ids.brokerIndex[i]];
        supported.modes[i].preferred=(i==0);
        if (!dpBuildTimingElement(supported.modes[i],i,0,entries[i])) return false;
    }
    char connector[37]{};
    if (!connectorUuid(connector)) return false;
    auto *props=dpNativeProperties(supported,entries,ids.count,connector,*edid,setElement);
    if (!props) return false;
    const auto &first=supported.modes[0];
    const uint32_t cm=edid->info.widthCm;
    const uint32_t dpi=cm?(uint32_t(first.width)*254u+cm*50u)/(cm*100u):96u;
    const bool ok=external->stageSink(desktop,props,ids,first,dpi);
    props->release();
    IOLog("GK3DP-R42: stage ok=%u %ux%u timings=%u from=%u\n",
          unsigned(ok),unsigned(first.width),unsigned(first.height),unsigned(ids.count),unsigned(count));
    return ok;
}
static bool publish(void *,bool add) {
    return !add || (external && desktop && desktop->token());
}
static bool createOfflineConnector() {
    IOService *parent=IOService::getResourceService();
    if (!parent) return false;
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
        externalNub=nub;
        __atomic_store_n(&external,fb,__ATOMIC_RELEASE);
        ok=true;
        IOLog("GK3DP-R42: offline dispext0 ready\n");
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
// Late probe runs directly after the primary framebuffer starts, before
// WindowServer enumerates IOMobileFramebuffer. An early cable can race it.
// The display-start path never waits on another driver or a DP worker.
static bool ensureConnector(bool wait) {
    static uint32_t starting=0;
    for (unsigned n=0;;++n) {
        if (__atomic_load_n(&external,__ATOMIC_ACQUIRE)) return true;
        uint32_t idle=0;
        if (__atomic_compare_exchange_n(&starting,&idle,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            const bool ok=__atomic_load_n(&external,__ATOMIC_ACQUIRE) || createOfflineConnector();
            __atomic_store_n(&starting,0u,__ATOMIC_RELEASE);
            return ok;
        }
        if (!wait || n>=200u) return false;
        IOSleep(5);
    }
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
    DesktopActivity *stats=nullptr;
};
static IOReturn action(OSObject *,void *arg,void *,void *,void *) {
    auto &a=*static_cast<Action *>(arg);
    auto *session=desktop;
    if (!session) return kIOReturnNotReady;
    switch (a.kind) {
        case Action::Connect: {
            const auto &in=*a.input;
            a.result=session->connect(*in.edid,in.index,in.front,in.back,in.ctx,in.sync,in.allowSingleSlot,in.control);
            break;
        }
        case Action::Frame:
            a.result=external && external->frame(a.token,a.abs,a.cont);
            if (external && a.stats) *a.stats=external->snapshot();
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
    if (!external) return false;
    auto *loop=external->getWorkLoop();
    return loop && loop->runAction(action,external,&a)==kIOReturnSuccess && a.result;
}
} // namespace

extern "C" void gaokun_dp_register_offline(void) {
    unsigned profile=0;
    if (!PE_parse_boot_argn("gk-dp-probe",&profile,sizeof(profile)) || profile!=3u) return;
    gaokun_dp_reserve_scanout();
    if (!ensureConnector(false)) IOLog("GK3DP-R42: offline attach deferred\n");
}

namespace GaokunDp {
DesktopHooks nativeDesktopHooks(void *ctx,bool (*ready)(void *,void *)) {
    return {ctx,stage,publish,notify,ready};
}
bool nativeDesktopConnect(DpDesktop &d,const NativeDesktopInput &input) {
    if (!input.edid || (desktop && desktop!=&d) || !ensureConnector(true)) return false;
    desktop=&d;
    Action a{Action::Connect,&input,0,0,0,false};
    return dispatch(a);
}
bool nativeDesktopFrame(uint32_t token,uint64_t abs,uint64_t cont,DesktopActivity *stats) {
    Action a{Action::Frame,nullptr,token,abs,cont,false,stats};return dispatch(a);
}
bool nativeDesktopStopFetch() {
    Action a{Action::Stop,nullptr,0,0,0,false};return dispatch(a);
}
bool nativeDesktopFinishDisconnect() {
    Action a{Action::Finish,nullptr,0,0,0,false};return dispatch(a);
}
} // namespace GaokunDp
