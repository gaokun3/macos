/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gaokun-aned — macOS 27.3 (26C62) Apple Neural Engine NSXPC daemon scaffold.
 *
 * Dynamically binds _ANEDaemonInterface() and _ANEDaemonInterfacePrivate() from
 * /System/Library/PrivateFrameworks/AppleNeuralEngine.framework via dlopen/dlsym
 * (zero hardcoded private protocol structs), listens on all 3 system ANE
 * MachServices (com.apple.appleneuralengine, com.apple.appleneuralengine.private,
 * com.apple.aneuserd), honors the zero-reboot kill switch
 * /private/var/db/gaokun-ane-disabled, manages /private/var/db/gaokun-ane cache,
 * and fails closed with standard com.apple.appleneuralengine NSErrors so CoreML
 * MLComputePlan cleanly falls back to MPSGraph/BNNSGraph.
 *
 * Supports --self-test for 100% offline anonymous NSXPC loopback verification
 * against real AppleNeuralEngine.framework without root or launchd.
 */

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <dlfcn.h>
#import <mach/mach_time.h>
#import <objc/runtime.h>

#include "gaokun_ane_abi.h"
#include "gaokun_aned_core.h"

#include <atomic>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern "C" {
int64_t sandbox_extension_consume(const char *extension_token);
int sandbox_extension_release(int64_t extension_handle);
}

typedef NSXPCInterface *(*AneDaemonInterfaceFn)(void);

typedef void (^AneBoolReplyBlock)(BOOL success, NSError * _Nullable error);
typedef void (^AneCompileReplyBlock)(BOOL success,
                                     NSDictionary * _Nullable modelAttributes,
                                     NSString * _Nullable cacheURLIdentifier,
                                     NSError * _Nullable error);
typedef void (^AneExistsForModelReplyBlock)(BOOL exists,
                                            NSString * _Nullable cacheURLIdentifier,
                                            NSError * _Nullable error);
typedef void (^AneLoadReplyBlock)(BOOL success,
                                  NSDictionary * _Nullable modelAttributes,
                                  uint64_t programHandle,
                                  uint64_t intermediateBufferHandle,
                                  int8_t queueDepth,
                                  uint32_t numInputs,
                                  uint32_t numOutputs,
                                  NSString * _Nullable cacheURLIdentifier,
                                  NSError * _Nullable error);

namespace {

struct ScopedSandboxToken {
    int64_t handle = -1;
    explicit ScopedSandboxToken(NSString * _Nullable token) {
        if (token && token.length > 0) {
            const char *utf8 = token.UTF8String;
            if (utf8 && utf8[0] != '\0') {
                handle = sandbox_extension_consume(utf8);
            }
        }
    }
    ~ScopedSandboxToken() {
        if (handle >= 0) {
            sandbox_extension_release(handle);
        }
    }
    ScopedSandboxToken(const ScopedSandboxToken &) = delete;
    ScopedSandboxToken &operator=(const ScopedSandboxToken &) = delete;
};

static uint64_t monotonicNowNs(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    uint64_t t = mach_absolute_time();
    return (t / tb.denom) * tb.numer + ((t % tb.denom) * tb.numer) / tb.denom;
}

static NSError *makeAneError(int32_t code, NSString *detail) {
    NSString *desc = detail.length > 0 ? detail : @"Gaokun3 ANE request unsupported";
    return [NSError errorWithDomain:@GAOKUN_ANE_ERROR_DOMAIN
                               code:(NSInteger)code
                           userInfo:@{ NSLocalizedDescriptionKey: desc }];
}

static NSString * _Nullable extractModelDirectory(id _Nullable model) {
    if (!model) return nil;
    SEL urlSel = NSSelectorFromString(@"modelURL");
    if ([model respondsToSelector:urlSel]) {
        id urlObj = [model valueForKey:@"modelURL"];
        if ([urlObj isKindOfClass:[NSURL class]]) {
            NSURL *u = (NSURL *)urlObj;
            if (u.isFileURL && u.path.length > 0) {
                return u.path;
            }
        }
    }
    SEL srcSel = NSSelectorFromString(@"sourceURL");
    if ([model respondsToSelector:srcSel]) {
        id srcObj = [model valueForKey:@"sourceURL"];
        if ([srcObj isKindOfClass:[NSURL class]]) {
            NSURL *u = (NSURL *)srcObj;
            if (u.isFileURL && u.path.length > 0) {
                return u.path;
            }
        }
    }
    return nil;
}

static NSString * _Nullable extractCacheIdentifier(id _Nullable model) {
    if (!model) return nil;
    SEL cidSel = NSSelectorFromString(@"cacheURLIdentifier");
    if ([model respondsToSelector:cidSel]) {
        id v = [model valueForKey:@"cacheURLIdentifier"];
        if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
            return (NSString *)v;
        }
    }
    return nil;
}

static uint64_t extractProgramHandle(id _Nullable model) {
    if (!model) return 0ULL;
    SEL phSel = NSSelectorFromString(@"programHandle");
    if ([model respondsToSelector:phSel]) {
        id v = [model valueForKey:@"programHandle"];
        if ([v isKindOfClass:[NSNumber class]]) {
            return [(NSNumber *)v unsignedLongLongValue];
        }
    }
    return 0ULL;
}

static BOOL connectionHasEntitlement(NSXPCConnection *conn, NSString *entitlement) {
    if (!conn || entitlement.length == 0) return NO;
    SEL valSel = NSSelectorFromString(@"valueForEntitlement:");
    if ([conn respondsToSelector:valSel]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Warc-performSelector-leaks"
        id val = [conn performSelector:valSel withObject:entitlement];
#pragma clang diagnostic pop
        if ([val isKindOfClass:[NSNumber class]] && [(NSNumber *)val boolValue]) {
            return YES;
        }
    }
    return NO;
}

static bool loadAneInterfaces(NSXPCInterface * __autoreleasing *outPub,
                              NSXPCInterface * __autoreleasing *outPriv) {
    void *handle = dlopen(GAOKUN_ANE_FRAMEWORK_PATH, RTLD_NOW);
    if (!handle) {
        fprintf(stderr, "gaokun-aned: dlopen(%s) failed: %s\n",
                GAOKUN_ANE_FRAMEWORK_PATH, dlerror());
        return false;
    }
    auto pubFn  = reinterpret_cast<AneDaemonInterfaceFn>(dlsym(handle, GAOKUN_ANE_SYM_DAEMON_IFACE));
    auto privFn = reinterpret_cast<AneDaemonInterfaceFn>(dlsym(handle, GAOKUN_ANE_SYM_DAEMON_IFACE_PRIVATE));
    if (!pubFn || !privFn) {
        fprintf(stderr, "gaokun-aned: missing ANE daemon interface symbols (pub=%p priv=%p)\n",
                (void *)pubFn, (void *)privFn);
        return false;
    }
    NSXPCInterface *pub = pubFn();
    NSXPCInterface *priv = privFn();
    if (!pub || !priv) {
        fprintf(stderr, "gaokun-aned: _ANEDaemonInterface returned nil\n");
        return false;
    }
    if (outPub) *outPub = pub;
    if (outPriv) *outPriv = priv;
    return true;
}

} /* namespace */

/* =========================================================================
 * GaokunAneSessionHandler — implements all 14 _ANEDaemonProtocol +
 * 3 _ANEDaemonProtocol_Private selectors verified on macOS 27.3 (26C62/26C91)
 * ========================================================================= */

@interface GaokunAneSessionHandler : NSObject
@property (nonatomic, assign, readonly) uint64_t clientId;
@property (nonatomic, assign, readonly) uint32_t ownerPid;
@property (nonatomic, assign, readonly) BOOL restricted;
@property (nonatomic, assign, readonly) BOOL entitledPrivate;
- (instancetype)initWithCore:(gaokun_aned_core_t *)core
                       queue:(dispatch_queue_t)queue
                    clientId:(uint64_t)clientId
                    ownerPid:(uint32_t)ownerPid
                  restricted:(BOOL)restricted
             entitledPrivate:(BOOL)entitledPrivate;
@end

@implementation GaokunAneSessionHandler {
    gaokun_aned_core_t *_core;
    dispatch_queue_t    _queue;
}

- (instancetype)initWithCore:(gaokun_aned_core_t *)core
                       queue:(dispatch_queue_t)queue
                    clientId:(uint64_t)clientId
                    ownerPid:(uint32_t)ownerPid
                  restricted:(BOOL)restricted
             entitledPrivate:(BOOL)entitledPrivate {
    self = [super init];
    if (self) {
        _core = core;
        _queue = queue;
        _clientId = clientId;
        _ownerPid = ownerPid;
        _restricted = restricted;
        _entitledPrivate = entitledPrivate;
    }
    return self;
}

- (void)compileModel:(id)model
    sandboxExtension:(NSString *)sandboxExtension
             options:(NSDictionary *)options
                 qos:(unsigned int)qos
           withReply:(AneCompileReplyBlock)reply {
    (void)options;
    dispatch_async(_queue, ^{
        ScopedSandboxToken sb(sandboxExtension);
        NSString *dir = extractModelDirectory(model);
        NSString *cid = extractCacheIdentifier(model);
        gaokun_aned_result_t res;
        gaokun_aned_compile(self->_core,
                            dir ? dir.UTF8String : NULL,
                            cid ? cid.UTF8String : NULL,
                            qos,
                            monotonicNowNs(),
                            &res);
        if (res.ok) {
            NSString *outCid = [NSString stringWithUTF8String:res.cache_id];
            reply(YES, @{}, outCid, nil);
        } else {
            NSString *detail = [NSString stringWithUTF8String:res.detail];
            reply(NO, nil, nil, makeAneError(res.ane_err_code, detail));
        }
    });
}

- (void)loadModel:(id)model
 sandboxExtension:(NSString *)sandboxExtension
          options:(NSDictionary *)options
              qos:(unsigned int)qos
        withReply:(AneLoadReplyBlock)reply {
    (void)options;
    dispatch_async(_queue, ^{
        ScopedSandboxToken sb(sandboxExtension);
        NSString *dir = extractModelDirectory(model);
        NSString *cid = extractCacheIdentifier(model);
        gaokun_aned_result_t res;
        gaokun_aned_load(self->_core,
                         self.clientId,
                         self.ownerPid,
                         dir ? dir.UTF8String : NULL,
                         cid ? cid.UTF8String : NULL,
                         qos,
                         monotonicNowNs(),
                         &res);
        if (res.ok) {
            NSString *outCid = [NSString stringWithUTF8String:res.cache_id];
            reply(YES, @{}, res.program_handle, res.intermediate_buffer_handle,
                  res.queue_depth, res.num_inputs, res.num_outputs, outCid, nil);
        } else {
            NSString *detail = [NSString stringWithUTF8String:res.detail];
            reply(NO, nil, 0ULL, 0ULL, 0, 0u, 0u, nil, makeAneError(res.ane_err_code, detail));
        }
    });
}

- (void)loadModelNewInstance:(id)model
                     options:(NSDictionary *)options
             modelInstParams:(id)modelInstParams
                         qos:(unsigned int)qos
                   withReply:(AneLoadReplyBlock)reply {
    (void)modelInstParams;
    [self loadModel:model sandboxExtension:@"" options:options qos:qos withReply:reply];
}

- (void)unloadModel:(id)model
            options:(NSDictionary *)options
                qos:(unsigned int)qos
          withReply:(AneBoolReplyBlock)reply {
    (void)options;
    (void)qos;
    dispatch_async(_queue, ^{
        uint64_t ph = extractProgramHandle(model);
        gaokun_aned_result_t res;
        gaokun_aned_unload(self->_core, self.clientId, ph, &res);
        if (res.ok) {
            reply(YES, nil);
        } else {
            NSString *detail = [NSString stringWithUTF8String:res.detail];
            reply(NO, makeAneError(res.ane_err_code, detail));
        }
    });
}

- (void)compiledModelExistsFor:(id)model withReply:(AneExistsForModelReplyBlock)reply {
    dispatch_async(_queue, ^{
        NSString *cid = extractCacheIdentifier(model);
        if (cid && gaokun_aned_compiled_exists(self->_core, cid.UTF8String)) {
            reply(YES, cid, nil);
        } else {
            reply(NO, nil, nil);
        }
    });
}

- (void)compiledModelExistsMatchingHash:(NSString *)hash withReply:(AneBoolReplyBlock)reply {
    dispatch_async(_queue, ^{
        BOOL exists = (hash && gaokun_aned_compiled_exists(self->_core, hash.UTF8String)) ? YES : NO;
        reply(exists, nil);
    });
}

- (void)compiledModelExistsInCacheFor:(NSString *)hash
                limitToCurrentProcess:(BOOL)limitToCurrentProcess
                            withReply:(AneBoolReplyBlock)reply {
    (void)limitToCurrentProcess;
    [self compiledModelExistsMatchingHash:hash withReply:reply];
}

- (void)purgeCompiledModel:(id)model withReply:(AneBoolReplyBlock)reply {
    dispatch_async(_queue, ^{
        NSString *cid = extractCacheIdentifier(model);
        if (cid) {
            (void)gaokun_aned_purge_cache_id(self->_core, cid.UTF8String);
        }
        reply(YES, nil);
    });
}

- (void)purgeCompiledModelMatchingHash:(NSString *)hash withReply:(AneBoolReplyBlock)reply {
    dispatch_async(_queue, ^{
        if (hash) {
            (void)gaokun_aned_purge_cache_id(self->_core, hash.UTF8String);
        }
        reply(YES, nil);
    });
}

- (void)prepareChainingWithModel:(id)model
                         options:(NSDictionary *)options
                     chainingReq:(id)chainingReq
                             qos:(unsigned int)qos
                       withReply:(AneBoolReplyBlock)reply {
    (void)model; (void)options; (void)chainingReq; (void)qos;
    /* Standard fallback per npu/02 §1.1: clients fall back to normal SendRequest. */
    reply(NO, makeAneError(GAOKUN_ANE_ERR_NOT_SUPPORTED,
                           @"prepareChainingWithModel: not supported on Gaokun3"));
}

- (void)updateCachedModelLocationForModelTrackedByHash:(NSString *)hash
                                            toAppGroup:(NSString *)appGroup
                                             withReply:(AneBoolReplyBlock)reply {
    (void)hash; (void)appGroup;
    reply(NO, makeAneError(GAOKUN_ANE_ERR_NOT_SUPPORTED,
                           @"updateCachedModelLocation not supported"));
}

- (void)updatePurgeabilityLevelForModelTrackedByHash:(NSString *)hash
                                                  to:(NSNumber *)level
                                           withReply:(AneBoolReplyBlock)reply {
    (void)hash; (void)level;
    reply(YES, nil);
}

- (void)updateSourcePathForModelTrackedByHash:(NSString *)hash
                                           to:(NSString *)path
                                    withReply:(AneBoolReplyBlock)reply {
    (void)hash; (void)path;
    reply(YES, nil);
}

- (void)reportTelemetryToPPS:(NSString *)category playload:(NSDictionary *)payload {
    /* One-way telemetry hook (exact macOS 27.3 Apple spelling: playload:). */
    (void)category;
    (void)payload;
}

/* --- _ANEDaemonProtocol_Private methods --- */

- (void)beginRealTimeTaskWithReply:(AneBoolReplyBlock)reply {
    if (!self.restricted || !self.entitledPrivate) {
        reply(NO, makeAneError(GAOKUN_ANE_ERR_ENTITLEMENT,
                               @"requires restricted connection and com.apple.aned.private.allow"));
        return;
    }
    reply(NO, makeAneError(GAOKUN_ANE_ERR_NOT_SUPPORTED,
                           @"realtime ANE task not supported on offline scaffold"));
}

- (void)endRealTimeTaskWithReply:(AneBoolReplyBlock)reply {
    if (!self.restricted || !self.entitledPrivate) {
        reply(NO, makeAneError(GAOKUN_ANE_ERR_ENTITLEMENT,
                               @"requires restricted connection and com.apple.aned.private.allow"));
        return;
    }
    reply(YES, nil);
}

- (void)echo:(NSString *)message withReply:(AneBoolReplyBlock)reply {
    if (!self.restricted || !self.entitledPrivate) {
        reply(NO, makeAneError(GAOKUN_ANE_ERR_ENTITLEMENT,
                               @"requires restricted connection and com.apple.aned.private.allow"));
        return;
    }
    dispatch_async(_queue, ^{
        if (gaokun_aned_is_bypassed(self->_core)) {
            reply(NO, makeAneError(GAOKUN_ANE_ERR_NOT_SUPPORTED, @"gaokun-ane bypassed"));
            return;
        }
        reply(message != nil, nil);
    });
}

@end

/* =========================================================================
 * GaokunAneListenerDelegate — manages incoming NSXPC connections & cleanup
 * ========================================================================= */

@interface GaokunAneListenerDelegate : NSObject <NSXPCListenerDelegate>
@property (nonatomic, assign, readonly) uint64_t lastAcceptedClientId;
- (instancetype)initWithCore:(gaokun_aned_core_t *)core
                       queue:(dispatch_queue_t)queue
                   interface:(NSXPCInterface *)iface
                  restricted:(BOOL)restricted
             allowUnentitled:(BOOL)allowUnentitled
             cleanupGroup:(dispatch_group_t _Nullable)cleanupGroup;
@end

@implementation GaokunAneListenerDelegate {
    gaokun_aned_core_t *_core;
    dispatch_queue_t    _queue;
    NSXPCInterface     *_interface;
    BOOL                _restricted;
    BOOL                _allowUnentitled;
    dispatch_group_t    _cleanupGroup;
    std::atomic<uint64_t> _lastAcceptedClientId;
}

- (uint64_t)lastAcceptedClientId {
    return _lastAcceptedClientId.load(std::memory_order_acquire);
}

- (instancetype)initWithCore:(gaokun_aned_core_t *)core
                       queue:(dispatch_queue_t)queue
                   interface:(NSXPCInterface *)iface
                  restricted:(BOOL)restricted
             allowUnentitled:(BOOL)allowUnentitled
             cleanupGroup:(dispatch_group_t _Nullable)cleanupGroup {
    self = [super init];
    if (self) {
        _core = core;
        _queue = queue;
        _interface = iface;
        _restricted = restricted;
        _allowUnentitled = allowUnentitled;
        _cleanupGroup = cleanupGroup;
        _lastAcceptedClientId.store(0ULL, std::memory_order_relaxed);
    }
    return self;
}

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)conn {
    (void)listener;
    BOOL entitled = _allowUnentitled
                        ? YES
                        : connectionHasEntitlement(conn, @GAOKUN_ANE_PRIVATE_ENTITLEMENT);
    uint64_t cid = gaokun_aned_alloc_client_id(_core);
    _lastAcceptedClientId.store(cid, std::memory_order_release);
    pid_t pid = conn.processIdentifier;
    uint32_t ownerPid = pid > 0 ? (uint32_t)pid : 0u;
    GaokunAneSessionHandler *handler = [[GaokunAneSessionHandler alloc] initWithCore:_core
                                                                               queue:_queue
                                                                            clientId:cid
                                                                            ownerPid:ownerPid
                                                                          restricted:_restricted
                                                                     entitledPrivate:entitled];
    conn.exportedInterface = _interface;
    conn.exportedObject = handler;

    gaokun_aned_core_t *core = _core;
    dispatch_queue_t q = _queue;
    dispatch_group_t grp = _cleanupGroup;
    if (grp) {
        dispatch_group_enter(grp);
    }
    conn.invalidationHandler = ^{
        dispatch_async(q, ^{
            (void)gaokun_aned_client_disconnected(core, cid);
            if (grp) {
                dispatch_group_leave(grp);
            }
        });
    };
    [conn resume];
    return YES;
}

@end

/* =========================================================================
 * Offline --self-test: verifies live AppleNeuralEngine.framework protocols,
 * exact selector conformance, anonymous NSXPC RPCs, and kill-switch bypass
 * ========================================================================= */

static bool verifyProtocolConformance(Class cls, Protocol *proto) {
    unsigned int count = 0;
    struct objc_method_description *methods = protocol_copyMethodDescriptionList(proto, YES, YES, &count);
    bool allOk = true;
    for (unsigned int i = 0; i < count; ++i) {
        SEL sel = methods[i].name;
        Method impl = class_getInstanceMethod(cls, sel);
        if (!impl) {
            fprintf(stderr, "gaokun-aned self-test FAIL: missing selector %s\n", sel_getName(sel));
            allOk = false;
            continue;
        }
        NSMethodSignature *protoSig = [NSMethodSignature signatureWithObjCTypes:methods[i].types];
        NSMethodSignature *implSig = [NSMethodSignature signatureWithObjCTypes:method_getTypeEncoding(impl)];
        if (protoSig.numberOfArguments != implSig.numberOfArguments ||
            strcmp(protoSig.methodReturnType, implSig.methodReturnType) != 0) {
            fprintf(stderr, "gaokun-aned self-test FAIL: signature mismatch on %s\n", sel_getName(sel));
            allOk = false;
            continue;
        }
        for (NSUInteger a = 0; a < protoSig.numberOfArguments; ++a) {
            if (strcmp([protoSig getArgumentTypeAtIndex:a], [implSig getArgumentTypeAtIndex:a]) != 0) {
                fprintf(stderr, "gaokun-aned self-test FAIL: arg %lu type mismatch on %s (%s vs %s)\n",
                        (unsigned long)a, sel_getName(sel),
                        [protoSig getArgumentTypeAtIndex:a], [implSig getArgumentTypeAtIndex:a]);
                allOk = false;
            }
        }
    }
    free(methods);
    unsigned int pcount = 0;
    Protocol * __unsafe_unretained *parents = protocol_copyProtocolList(proto, &pcount);
    for (unsigned int i = 0; i < pcount; ++i) {
        if (!verifyProtocolConformance(cls, parents[i])) {
            allOk = false;
        }
    }
    free(parents);
    return allOk;
}

static int runSelfTest(const char *bypassPath, const char *cacheDir) {
    @autoreleasepool {
        NSXPCInterface *pubIface = nil;
        NSXPCInterface *privIface = nil;
        if (!loadAneInterfaces(&pubIface, &privIface)) {
            return 2;
        }
        if (!verifyProtocolConformance([GaokunAneSessionHandler class], pubIface.protocol) ||
            !verifyProtocolConformance([GaokunAneSessionHandler class], privIface.protocol)) {
            return 3;
        }

        gaokun_aned_core_t core;
        gaokun_aned_config_t cfg = {};
        cfg.bypass_flag_path = bypassPath;
        cfg.cache_dir = cacheDir;
        if (!gaokun_aned_core_init(&core, &cfg)) {
            fprintf(stderr, "gaokun-aned self-test FAIL: core_init\n");
            return 4;
        }
        gaokun_aned_disable_self_ane_routing(&core);

        dispatch_queue_t q = dispatch_queue_create("com.gaokun3.aned.selftest", DISPATCH_QUEUE_SERIAL);
        dispatch_group_t cleanupGroup = dispatch_group_create();

        /* 1. Public anonymous NSXPC loopback */
        NSXPCListener *pubListener = [NSXPCListener anonymousListener];
        GaokunAneListenerDelegate *pubDel =
            [[GaokunAneListenerDelegate alloc] initWithCore:&core
                                                      queue:q
                                                  interface:pubIface
                                                 restricted:NO
                                            allowUnentitled:NO
                                            cleanupGroup:cleanupGroup];
        pubListener.delegate = pubDel;
        [pubListener resume];

        NSXPCConnection *pubConn = [[NSXPCConnection alloc] initWithListenerEndpoint:pubListener.endpoint];
        pubConn.remoteObjectInterface = pubIface;
        [pubConn resume];

        __block BOOL gotReply = NO;
        __block NSError *gotErr = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);

        id proxy = [pubConn remoteObjectProxyWithErrorHandler:^(NSError *err) {
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];

        /* Test fail-closed prepareChainingWithModel: -> domain com.apple.appleneuralengine code 25 */
        [proxy prepareChainingWithModel:nil options:@{} chainingReq:nil qos:0x15u
                              withReply:^(BOOL ok, NSError *err) {
            gotReply = !ok;
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 ||
            !gotReply || !gotErr ||
            ![gotErr.domain isEqualToString:@GAOKUN_ANE_ERROR_DOMAIN] ||
            gotErr.code != GAOKUN_ANE_ERR_NOT_SUPPORTED) {
            fprintf(stderr, "gaokun-aned self-test FAIL: prepareChaining reply=%d err=%s\n",
                    gotReply, gotErr ? gotErr.description.UTF8String : "(nil)");
            return 5;
        }

        /* Test fail-closed compileModel: (nil model -> invalidModel / notSupported, CoreML falls back) */
        gotReply = NO;
        gotErr = nil;
        [proxy compileModel:nil sandboxExtension:@"" options:@{} qos:0x19u
                  withReply:^(BOOL ok, NSDictionary *attrs, NSString *cid, NSError *err) {
            (void)attrs; (void)cid;
            gotReply = !ok;
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 ||
            !gotReply || !gotErr ||
            ![gotErr.domain isEqualToString:@GAOKUN_ANE_ERROR_DOMAIN]) {
            fprintf(stderr, "gaokun-aned self-test FAIL: compileModel reply=%d err=%s\n",
                    gotReply, gotErr ? gotErr.description.UTF8String : "(nil)");
            return 6;
        }

        /* Test 9-arg loadModel: reply block signature over real NSXPC */
        gotReply = NO;
        gotErr = nil;
        [proxy loadModel:nil sandboxExtension:@"" options:@{} qos:0x19u
               withReply:^(BOOL ok, NSDictionary *attrs, uint64_t ph, uint64_t ibh,
                           int8_t qd, uint32_t nin, uint32_t nout, NSString *cid, NSError *err) {
            (void)attrs; (void)ibh; (void)qd; (void)nin; (void)nout; (void)cid;
            gotReply = (!ok && ph == 0ULL);
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 ||
            !gotReply || !gotErr ||
            ![gotErr.domain isEqualToString:@GAOKUN_ANE_ERROR_DOMAIN]) {
            fprintf(stderr, "gaokun-aned self-test FAIL: loadModel reply=%d err=%s\n",
                    gotReply, gotErr ? gotErr.description.UTF8String : "(nil)");
            return 7;
        }

        /* Test compiledModelExistsInCacheFor:limitToCurrentProcess:withReply: (macOS 27 method) */
        gotReply = NO;
        [proxy compiledModelExistsInCacheFor:@"nonexistent_hash" limitToCurrentProcess:YES
                                   withReply:^(BOOL exists, NSError *err) {
            gotReply = (!exists && err == nil);
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 || !gotReply) {
            fprintf(stderr, "gaokun-aned self-test FAIL: compiledModelExistsInCacheFor\n");
            return 8;
        }

        /* Test compiledModelExistsFor: (3-arg reply), loadModelNewInstance: (9-arg reply) & unloadModel: */
        gotReply = NO;
        [proxy compiledModelExistsFor:nil withReply:^(BOOL exists, NSString *cid, NSError *err) {
            gotReply = (!exists && cid == nil && err == nil);
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 || !gotReply) {
            fprintf(stderr, "gaokun-aned self-test FAIL: compiledModelExistsFor\n");
            return 14;
        }

        gotReply = NO;
        gotErr = nil;
        [proxy loadModelNewInstance:nil options:@{} modelInstParams:nil qos:0x19u
                          withReply:^(BOOL ok, NSDictionary *attrs, uint64_t ph, uint64_t ibh,
                                      int8_t qd, uint32_t nin, uint32_t nout, NSString *cid, NSError *err) {
            (void)attrs; (void)ibh; (void)qd; (void)nin; (void)nout; (void)cid;
            gotReply = (!ok && ph == 0ULL);
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 ||
            !gotReply || !gotErr) {
            fprintf(stderr, "gaokun-aned self-test FAIL: loadModelNewInstance\n");
            return 15;
        }

        gotReply = NO;
        gotErr = nil;
        [proxy unloadModel:nil options:@{} qos:0x15u withReply:^(BOOL ok, NSError *err) {
            gotReply = !ok;
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 ||
            !gotReply || !gotErr || gotErr.code != GAOKUN_ANE_ERR_MODEL_ID_NOT_FOUND) {
            fprintf(stderr, "gaokun-aned self-test FAIL: unloadModel\n");
            return 16;
        }

        /* Test one-way reportTelemetryToPPS:playload: */
        [proxy reportTelemetryToPPS:@"ANE" playload:@{ @"test": @1 }];

        [pubConn invalidate];
        [pubListener invalidate];

        /* 2. Private anonymous NSXPC loopback: unentitled denied (code 1), entitled allowed + bypass toggle */
        NSXPCListener *privDeniedListener = [NSXPCListener anonymousListener];
        GaokunAneListenerDelegate *privDeniedDel =
            [[GaokunAneListenerDelegate alloc] initWithCore:&core
                                                      queue:q
                                                  interface:privIface
                                                 restricted:YES
                                            allowUnentitled:NO
                                            cleanupGroup:cleanupGroup];
        privDeniedListener.delegate = privDeniedDel;
        [privDeniedListener resume];

        NSXPCConnection *privDeniedConn =
            [[NSXPCConnection alloc] initWithListenerEndpoint:privDeniedListener.endpoint];
        privDeniedConn.remoteObjectInterface = privIface;
        [privDeniedConn resume];

        gotReply = NO;
        gotErr = nil;
        [[privDeniedConn remoteObjectProxy] echo:@"ping" withReply:^(BOOL ok, NSError *err) {
            gotReply = !ok;
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 ||
            !gotReply || !gotErr || gotErr.code != GAOKUN_ANE_ERR_ENTITLEMENT) {
            fprintf(stderr, "gaokun-aned self-test FAIL: unentitled private echo\n");
            return 9;
        }
        [privDeniedConn invalidate];
        [privDeniedListener invalidate];

        NSXPCListener *privOkListener = [NSXPCListener anonymousListener];
        GaokunAneListenerDelegate *privOkDel =
            [[GaokunAneListenerDelegate alloc] initWithCore:&core
                                                      queue:q
                                                  interface:privIface
                                                 restricted:YES
                                            allowUnentitled:YES
                                            cleanupGroup:cleanupGroup];
        privOkListener.delegate = privOkDel;
        [privOkListener resume];

        NSXPCConnection *privOkConn =
            [[NSXPCConnection alloc] initWithListenerEndpoint:privOkListener.endpoint];
        privOkConn.remoteObjectInterface = privIface;
        [privOkConn resume];

        gotReply = NO;
        gotErr = nil;
        [[privOkConn remoteObjectProxy] echo:@"ping" withReply:^(BOOL ok, NSError *err) {
            gotReply = (ok && err == nil);
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 || !gotReply) {
            fprintf(stderr, "gaokun-aned self-test FAIL: entitled private echo\n");
            return 10;
        }

        /* Activate zero-reboot bypass flag -> echo immediately fails closed with code 25 */
        FILE *fp = fopen(bypassPath, "wb");
        if (!fp) {
            fprintf(stderr, "gaokun-aned self-test FAIL: cannot create bypass file\n");
            return 11;
        }
        fclose(fp);

        gotReply = NO;
        gotErr = nil;
        [[privOkConn remoteObjectProxy] echo:@"ping" withReply:^(BOOL ok, NSError *err) {
            gotReply = !ok;
            gotErr = err;
            dispatch_semaphore_signal(sem);
        }];
        int waitRc = (int)dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
        unlink(bypassPath);
        if (waitRc != 0 || !gotReply || !gotErr || gotErr.code != GAOKUN_ANE_ERR_NOT_SUPPORTED) {
            fprintf(stderr, "gaokun-aned self-test FAIL: bypassed private echo\n");
            return 12;
        }

        [privOkConn invalidate];
        [privOkListener invalidate];
        if (dispatch_group_wait(cleanupGroup, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
            fprintf(stderr, "gaokun-aned self-test FAIL: cleanupGroup timeout\n");
            return 13;
        }
        dispatch_sync(q, ^{});

        /* Verify all 3 listener delegates issued strictly disjoint non-zero clientIds across 1 shared core. */
        uint64_t cidPub = pubDel.lastAcceptedClientId;
        uint64_t cidPrivDenied = privDeniedDel.lastAcceptedClientId;
        uint64_t cidPrivOk = privOkDel.lastAcceptedClientId;
        if (cidPub == 0ULL || cidPrivDenied == 0ULL || cidPrivOk == 0ULL ||
            cidPub == cidPrivDenied || cidPub == cidPrivOk || cidPrivDenied == cidPrivOk) {
            fprintf(stderr, "gaokun-aned self-test FAIL: clientId collision (%llu, %llu, %llu)\n",
                    (unsigned long long)cidPub,
                    (unsigned long long)cidPrivDenied,
                    (unsigned long long)cidPrivOk);
            return 17;
        }

        printf("PASS gaokun-aned NSXPC self-test (17/17 selectors + disjoint clientIds + live AppleNeuralEngine.framework + bypass)\n");
        return 0;
    }
}

/* Retain daemon listeners, weak-bound delegates, queue, and timer in static storage
 * so ObjC ARC cannot eagerly release them before dispatch_main() (ARC §4.2). */
static gaokun_aned_core_t gCore;
static dispatch_queue_t gCoreQueue = nil;
static dispatch_source_t gReaper = nil;
static GaokunAneListenerDelegate *gPubDel = nil;
static GaokunAneListenerDelegate *gPrivDel = nil;
static GaokunAneListenerDelegate *gUserDel = nil;
static NSXPCListener *gPubListener = nil;
static NSXPCListener *gPrivListener = nil;
static NSXPCListener *gUserListener = nil;

int main(int argc, char **argv) {
    bool selfTest = false;
    const char *bypassPath = GAOKUN_ANE_BYPASS_FLAG_PATH;
    const char *cacheDir = GAOKUN_ANE_CACHE_DIR;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--self-test") == 0) {
            selfTest = true;
        } else if (strcmp(argv[i], "--bypass-path") == 0 && i + 1 < argc) {
            bypassPath = argv[++i];
        } else if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            cacheDir = argv[++i];
        } else {
            fprintf(stderr, "usage: gaokun-aned [--self-test] [--bypass-path PATH] [--cache-dir DIR]\n");
            return 1;
        }
    }

    if (selfTest) {
        return runSelfTest(bypassPath, cacheDir);
    }

    @autoreleasepool {
        NSXPCInterface *pubIface = nil;
        NSXPCInterface *privIface = nil;
        if (!loadAneInterfaces(&pubIface, &privIface)) {
            return 1;
        }

        gaokun_aned_config_t cfg = {};
        cfg.bypass_flag_path = bypassPath;
        cfg.cache_dir = cacheDir;
        if (!gaokun_aned_core_init(&gCore, &cfg)) {
            fprintf(stderr, "gaokun-aned: core init failed\n");
            return 1;
        }
        gaokun_aned_disable_self_ane_routing(&gCore);

        gCoreQueue = dispatch_queue_create("com.gaokun3.aned.core", DISPATCH_QUEUE_SERIAL);

        gPubDel =
            [[GaokunAneListenerDelegate alloc] initWithCore:&gCore queue:gCoreQueue interface:pubIface
                                                 restricted:NO allowUnentitled:NO cleanupGroup:nil];
        gPrivDel =
            [[GaokunAneListenerDelegate alloc] initWithCore:&gCore queue:gCoreQueue interface:privIface
                                                 restricted:YES allowUnentitled:NO cleanupGroup:nil];
        gUserDel =
            [[GaokunAneListenerDelegate alloc] initWithCore:&gCore queue:gCoreQueue interface:pubIface
                                                 restricted:NO allowUnentitled:NO cleanupGroup:nil];

        gPubListener =
            [[NSXPCListener alloc] initWithMachServiceName:@GAOKUN_ANE_MACH_SERVICE_PUBLIC];
        gPrivListener =
            [[NSXPCListener alloc] initWithMachServiceName:@GAOKUN_ANE_MACH_SERVICE_PRIVATE];
        gUserListener =
            [[NSXPCListener alloc] initWithMachServiceName:@GAOKUN_ANE_MACH_SERVICE_USER];

        gPubListener.delegate = gPubDel;
        gPrivListener.delegate = gPrivDel;
        gUserListener.delegate = gUserDel;

        [gPubListener resume];
        [gPrivListener resume];
        [gUserListener resume];

        /* 15-second periodic idle memory reaper (evicts resident slots idle >= 60 s). */
        gReaper = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gCoreQueue);
        dispatch_source_set_timer(gReaper,
                                  dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC),
                                  15 * NSEC_PER_SEC,
                                  1 * NSEC_PER_SEC);
        dispatch_source_set_event_handler(gReaper, ^{
            (void)gaokun_aned_reap_idle(&gCore, monotonicNowNs());
        });
        dispatch_resume(gReaper);

        dispatch_main();
    }
    return 0;
}
