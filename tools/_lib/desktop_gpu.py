"""Gaokun3 physical GPU objects. Adapt the pinned pipa sources only in the build tree."""

from paths import kernel_src_pins
import release_apfs as release_os
import json
import os
import shutil
import subprocess as sp
import sys

from d30 import R, require
from stack import U, X, read, run

SOURCE = X / "src/Adreno650"
GPU = R / "gpu/native"


def edit(text, start, end, body):
    a = text.index(start)
    return text[:a] + body + text[text.index(end, a + len(start)) :]


def core(ring):
    pins = kernel_src_pins()
    require(
        read("git", "-C", SOURCE, "rev-parse", "HEAD") == pins["xVanTuring/Adreno650"]
        and not read("git", "-C", SOURCE, "status", "--porcelain", "-uno"),
        "Adreno650 input changed",
    )
    names = [
        "SmmuContext",
        "SmmuMemory",
        "Memory",
        "Cpu",
        "Vm",
        "Submit",
        "Timer",
        "UserClient",
        "Publish",
    ]
    for src in SOURCE.glob("*.h"):
        if src.name not in ("NativeAdrenoRing.h", "NativeAdrenoCpInit.h"):
            shutil.copyfile(src, ring / src.name)
    for name in names:
        src = SOURCE / f"NativeAdreno{name}.cpp"
        shutil.copyfile(src, ring / src.name)
    run("git", "apply", "--no-index", GPU / "a690-host16k.patch", cwd=ring)
    if os.environ.get("GK3_BUILD_KIND") == "stable":
        shutil.copyfile(
            R / "board/gaokun3/display/GaokunParallel.h", ring / "GaokunParallel.h"
        )
        run("git", "apply", "--no-index", GPU / "parallel-cache.patch", cwd=ring)
    # ArmSmmu4KLive uses the newer, sparse page provider. Take its matching
    # pair from the same revision as the ring and use pipa's 650 VM logic.
    for name in ("NativeAdrenoSmmuMemory", "NativeAdrenoSmmuContext"):
        for ext in (".cpp", ".h"):
            src = X / "src/Adreno740" / (name + ext)
            (ring / src.name).write_text(
                src.read_text().replace(
                    "    NativeAdrenoNotePhase(NativeAdrenoPhaseTable,bytes);", ""
                )
            )
    vm = ring / "NativeAdrenoVm.cpp"
    newer = (X / "src/Adreno740" / vm.name).read_text()
    sig = "static bool validBinding("
    binding = newer[newer.index(sig) : newer.index("\n}", newer.index(sig))]
    s = edit(vm.read_text(), sig, "\n}", binding)
    s = edit(
        s,
        "if(r.arena && overlap(span.physical,span.bytes,",
        "return kIOReturnBadArgument;",
        "if(r.arena && r.tables->overlaps(span.physical,span.bytes))",
    )
    vm.write_text(s)
    header = ring / "NativeAdrenoVm.h"
    s = (
        header.read_text()
        .replace("NativeAdrenoMemory *tables;", "NativeAdrenoTablePages *tables;")
        .replace(
            "    IOReturn detach();",
            "    IOReturn installCp(const ArmSmmu4KRange *, size_t);\n    IOReturn detach();",
        )
    )
    require("installCp(" in s, "A650 VM extension point")
    if os.environ.get("GK3_BUILD_KIND") == "stable":
        s = s.replace("    NativeAdrenoVm()=default;",
                      '#include "GaokunLiveVm.inc"\n    NativeAdrenoVm()=default;')
        require("GaokunLiveVm.inc" in s, "renderer import lookup")
    header.write_text(s)
    with (ring / "NativeAdrenoVm.cpp").open("a") as f:
        f.write('\n#include "GaokunFixed.inc"\n')
    submit = ring / "NativeAdrenoSubmit.cpp"
    # Never reset or write a second doorbell in response to a late fence.
    # The pipa stall dump also reads A7xx BV registers absent from this CP.
    s = edit(
        submit.read_text(),
        "static void peekIb(",
        "/* The IBs of the last submissions:",
        "",
    )
    s = edit(
        s,
        "/* A stage runs once per stalled fence:",
        "IOReturn NativeAdrenoSubmit::wait(",
        """void NativeAdrenoSubmit::noteStall(uint32_t observed,const NativeAdrenoRingClock *) {
    native_adreno_stall[0]=observed+1;
    native_adreno_stall[1]=native_adreno_stall[1]+1;
}
""",
    )
    if os.environ.get("GK3_BUILD_KIND") == "stable":
        # These callbacks run inside the original dispatch lock. Invalidate
        # before quarantining even if publishMapped returns via fail().
        hook = 'extern "C" void gaokun_publish_window(bool);\n'
        code = vm.read_text()
        # BoFree and clientClose can race the released display wait. Rejoin
        # only the protected source, then apply the unmodified jobs veto.
        unmap = "IOReturn NativeAdrenoVm::unmap(uint64_t handle)"
        veto = "    if(record->jobs)return kIOReturnBusy;"
        require(code.count(unmap) == code.count(veto) == 1 and
                code.index(unmap) < code.index(veto), "A690 unmap guard changed")
        code = code.replace(unmap,
            'extern "C" void gaokun_live_before_unmap(const void *,uint64_t);\n' + unmap
        ).replace(veto, "    if(record->jobs)gaokun_live_before_unmap(this,handle);\n" + veto)
        fail = "poisoned_=true;result_.operation=status;"
        require(code.count(fail) == 1, "A690 VM quarantine entry changed")
        vm.write_text(hook + code.replace(fail, "gaokun_publish_window(false);" + fail))
        publish = "IOReturn status=vm_->publishMapped();"
        require(s.count(publish) == 1, "A690 publish interval changed")
        s = hook + s.replace(
            publish,
            "gaokun_publish_window(true);\n    " + publish + "\n    gaokun_publish_window(false);",
        )
        # Mirror the single A690 FIFO's successful user submits. The display
        # reads this for diagnostics only, without entering the global lock.
        issue = "status=ring_->submitFramed(words,word_count,&value);"
        require(s.count(issue) == 1, "A690 submission point changed")
        # Declarations must follow the include of the kernel types (uint32_t).
        include = '#include <IOKit/IOLib.h>\n'
        require(s.count(include) == 1, "A690 submit include changed")
        s = s.replace(
            include,
            include
            + 'extern "C" unsigned gk_display_submit;\n'
            + 'extern "C" void gaokun_frame_trace_submit(uint32_t);\n',
        )
        s = s.replace(
            issue,
            issue
            + "\n    if(!status)gaokun_frame_trace_submit(value);"
            + "\n    if(!status)__atomic_store_n(&gk_display_submit,value,__ATOMIC_RELEASE);",
        )
        # FrameTrace completion hook: only on the two validated ring observation
        # paths (observeFence and wait), never on a failed/poisoned read and not
        # in a primary IRQ.  Same source is used by host tests unchanged.
        trace_ring = ring / "NativeAdrenoRing.cpp"
        rc = trace_ring.read_text()
        obs = "        if(value>=fence)return NativeAdrenoRingFenceComplete;"
        require(rc.count(obs) == 1, "A690 observeFence completion point changed")
        rc = rc.replace(
            obs,
            "        if(value>=fence) {gaokun_frame_trace_fence(fence);return NativeAdrenoRingFenceComplete;}",
        )
        wait = (
            "        if(value>=fence) {if(value>seqno_) {poison();return NativeAdrenoRingFencePoisoned;}completed_=value;\n"
            "            return NativeAdrenoRingFenceComplete;}"
        )
        require(rc.count(wait) == 1, "A690 ring wait completion point changed")
        rc = rc.replace(
            wait,
            "        if(value>=fence) {if(value>seqno_) {poison();return NativeAdrenoRingFencePoisoned;}completed_=value;\n"
            "            gaokun_frame_trace_fence(fence);\n"
            "            return NativeAdrenoRingFenceComplete;}",
        )
        require(rc.count(include) == 1, "A690 ring include changed")
        trace_ring.write_text(
            rc.replace(
                include,
                include + 'extern "C" void gaokun_frame_trace_fence(uint32_t);\n',
            )
        )
    submit.write_text(s.replace("native_adreno_unstick[13]=timeout_us;", ""))
    # gk-pt runtime trigger: the next user submission that passes here (under the publish lock) may switch the CP table.
    hook = 'extern "C" bool gaokun_pt_take(uint64_t *);\n'
    call = "    status=ring_->submitFramed(words,word_count,&value);"
    require(s.count(call) == 1, "A690 submit call changed")
    s = hook + s.replace(call, "    {uint64_t gkpt=0;if(gaokun_pt_take(&gkpt))ring_->useTable(gkpt);}\n" + call)
    pub = ring / "NativeAdrenoPublish.cpp"
    s = pub.read_text().replace('"backboardd"', '"WindowServer"')
    # One hardware address space. Restrict direct IB submission to the platform
    # compositor and its owning task. Leave the normal XNU MAC/filter gates intact.
    s = edit(
        s,
        "/* The two sandbox gates",
        'extern "C" volatile uint32_t native_adreno_trace_stage;',
        """
extern "C" int csproc_get_platform_binary(struct proc *);
extern "C" struct proc *current_proc(void);
extern "C" const char *csproc_get_identity(struct proc *);
extern "C" uint32_t kauth_getuid(void);
extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);
extern "C" uint32_t gaokun_flush_epoch(void);
extern "C" bool gaokun_await_flush(uint32_t,uint64_t);
#if GK3_MAIN
extern "C" void gaokun_wallpaper_denied(const char *);
#endif
static uint32_t gkPluginStep;
static bool sandboxTask(const char *name) {
    unsigned enabled=0;
    if(!PE_parse_boot_argn("gk-nms",&enabled,sizeof enabled) || enabled!=1)return false;
    return kauth_getuid()==0 && !strcmp(name,"nm_a690_m3");
}
static bool desktopTask() {
    char name[20]={};
    proc_selfname(name,sizeof name);
    const char *identity=csproc_get_identity(current_proc());
    if(!strcmp(name,"WindowServer") && csproc_get_platform_binary(current_proc()) &&
        identity && !strcmp(identity,"com.apple.WindowServer"))return true;
    return sandboxTask(name);
}
// gk-apps=1: let ordinary processes open the accelerator for Metal. They take
// client slots 1..3 (170 MiB windows of the shared A650 aperture) and never
// the scanout, mailbox, handoff or export paths. Wallpaper renderers stay
// refused as before. Shared GPU address space: no hardware isolation yet.
static bool appTask() {
    unsigned enabled=0;
    if(!PE_parse_boot_argn("gk-apps",&enabled,sizeof enabled) || enabled!=1)return false;
    char name[32]={};
    proc_selfname(name,sizeof name);
    if(!name[0] || !strncasecmp(name,"Wallpaper",9) || !strncasecmp(name,"IdleScreen",10) ||
       !strncasecmp(name,"ScreenSaver",11) || !strncasecmp(name,"Aerial",6))return false;
    return true;
}
""",
    )
    s = edit(
        s,
        "    /* Progress markers:",
        "    shiftName(native_adreno_metal_diag.opener);",
        """
    if(owningTask!=current_task())return kIOReturnNotPermitted;
    if((type>>16)==NativeAdrenoPluginOpenType && (type&0xff00)==0x6800 && desktopTask()) {
        __atomic_store_n(&gkPluginStep,type&0xffff,__ATOMIC_RELAXED);
        return kIOReturnUnsupported;
    }
    if(type!=NativeAdrenoPluginOpenType)return kIOReturnUnsupported;
    if(!desktopTask() && !appTask()) {
#if GK3_MAIN
        char name[32]={};
        proc_selfname(name,sizeof name);
        gaokun_wallpaper_denied(name);
#endif
        return kIOReturnNotPermitted;
    }
""",
    )
    s = edit(
        s,
        "    /* IOService::newUserClient attaches",
        "    /* limit caps",
        """
    if(!provider || !connection->attach(provider)) {
        connection->release();
        return kIOReturnNotAttached;
    }
    if(!connection->start(provider)) {
        connection->detach(provider);
        connection->release();
        return kIOReturnNotReady;
    }
    const bool kernel=false;
    char opener[20]={};
    proc_selfname(opener,sizeof opener);
""",
    )
    s = edit(
        s,
        "    if(type==NativeAdrenoScanoutType)",
        "    if(type==NativeAdrenoMailboxType)",
        """
    if((!desktopTask() && !appTask()) || type==NativeAdrenoScanoutType || type==NativeAdrenoMailboxType)
        return kIOReturnNotPermitted;
""",
    )
    s = edit(
        s,
        "    if(method>=NativeAdrenoHandoffBase",
        "    if(method==NativeAdrenoMethodBoCpuUnmap",
        """
    if(method>=NativeAdrenoHandoffBase || method==NativeAdrenoExportMethod)
        return kIOReturnUnsupported;
""",
    )
    s = s.replace(
        "    /* One entry per ABI method;",
        """    if(!desktopTask() && !appTask())return kIOReturnNotPermitted;
    /* One entry per ABI method;""",
    )
    s = s.replace(
        'service->setName("NativeAdrenoGpu");', 'service->setName("NativeAdrenoGPU");'
    )
    require(
        "NativeSandboxGrant" not in s and 'service->setName("NativeAdrenoGPU")' in s,
        "publication drift",
    )
    s = edit(
        s, "    /* The mailbox page and its poller", "    IOLockUnlock(g.lock);", ""
    )
    s = s.replace("volatile bool gPollerStarted=false;", "")
    # Sample the epoch before the locked poll. The timeout path is already
    # outside g.lock and the next iteration checks the owning connection.
    poll = (
        "            status=connection->live_?connection->core_->dispatch(method,&poll,"
    )
    pause = "if(!g.clock.idle || g.clock.idle(g.clock.cookie))break;"
    require(s.count(poll) == 1 and s.count(pause) == 1, "WaitFence ABI changed")
    s = s.replace(poll, "            const auto epoch=gaokun_flush_epoch();\n" + poll)
    s = s.replace(pause, "if(!gaokun_await_flush(epoch,timeout_us-waited))break;")
    require(s.count("g.published=true;") == 1, "publication guard")
    s = s.replace(
        "g.published=true;", "__atomic_store_n(&g.published,true,__ATOMIC_RELEASE);"
    )
    # A refused connection was attached and started above: detach it, or it
    # stays in the registry under the accelerator for the rest of the boot.
    refusal = "    if(refusal) {\n        connection->release();"
    require(s.count(refusal) == 1, "refusal path changed")
    s = s.replace(refusal, "    if(refusal) {\n        connection->stop(provider);\n        connection->detach(provider);\n        connection->release();")
    pub.write_text(s + '\n#include "GaokunStats.inc"\n')
    if os.environ.get("GK3_BUILD_KIND") == "stable":
        # Reuse the installed Turnip legacy manifest format. This patch
        # applies to the staged A690 driver only, after the A2a hooks.
        run("git", "apply", "--no-index", GPU / "cache-scope.patch", cwd=ring)
        run("git", "apply", "--no-index", GPU / "preflight.patch", cwd=ring)
        run("git", "apply", "--no-index", GPU / "coherence.patch", cwd=ring)
        # Pipa 01db67e0620f: both exits from runCore release the connection
        # lock. Notify after unlock only, never from a partially prepared BO.
        code = pub.read_text()
        for following in ("            waited=g.clock.now_us", "    }\n    if(retained)connection->release();"):
            edge = "IOLockUnlock(g.lock);\n" + following
            require(code.count(edge) == 1, "A690 runCore unlock point changed")
            indent = " " * (12 if "waited" in following else 8)
            notify = "IOLockUnlock(g.lock);\n" + indent + "gaokun_display_gate_released();\n"
            code = code.replace(edge, notify + following)
        pub.write_text('extern "C" void gaokun_display_gate_released(void);\n' + code)
        run("git", "apply", "--no-index", GPU / "manifest-flex.patch", cwd=ring)
        run("git", "apply", "--no-index", GPU / "wc-frames.patch", cwd=ring)
    if os.environ.get("A740_PORT_VM") == "1":
        # Base port experiment: Adreno740 VM/Memory/ABI group replaces the A650-derived copies; callers adapt below.
        # Keep the A650 fixed HandleIndex for the A650-derived UserClient; the A740 VM gets its dynamic index under a new name.
        names740 = ("NativeAdrenoVm.h", "NativeAdrenoVm.cpp", "NativeAdrenoMemory.h", "NativeAdrenoMemory.cpp", "NativeAdrenoABI.h", "NativeAdrenoPhysPageIndex.h", "NativeAdrenoVmAlias.h")
        for name in names740:
            shutil.copyfile(X / "src/Adreno740" / name, ring / name)
        # A740 Memory links against the A740 pool; the A650-derived board glue does not provide it.
        for name in ("NativeAdrenoPool.h", "NativeAdrenoPool.cpp"):
            shutil.copyfile(X / "src/Adreno740" / name, ring / name)
        glue = (ring / "NativeAdrenoA740PortGlue.cpp")
        glue.write_text("\n".join([
            "/* gk base-port glue (experiment only, never installed): symbols the A740 Memory/Pool expect from its platform. */",
            "#include <stdint.h>",
            "#include <stddef.h>",
            "#include <IOKit/IOLib.h>",
            "extern \"C\" { volatile uint32_t native_adreno_pool_stats[8]; }",
            "/* The kernel has no native_pmap_user_mappings on this board; the weak import stays unresolved otherwise. */",
            "extern \"C\" unsigned int native_pmap_user_mappings(unsigned int,void **,uint64_t *,char *) {return 0;}",
            "/* A690's Cpu.cpp is A650-derived and has no A740 uncached-page predicate: report cached (conservative maintenance). */",
            "struct NativeAdrenoPhysicalSpan;",
            "bool NativeAdrenoPagesUncached(const NativeAdrenoPhysicalSpan *,size_t) {return false;}",
            "/* Platform hooks A740 Pool/Cpu need; the pool range is its physical address (A740 Cpu.cpp semantics). */",
            "void NativeAdrenoNotePhase(unsigned,size_t) {}",
            "void *NativeAdrenoPoolMapRange(uint64_t physical,size_t bytes,void **owner) {if(!owner||!physical||!bytes||((physical|bytes)&4095))return nullptr;*owner=nullptr;return reinterpret_cast<void *>(physical);}",
            "/* gk compile-only: the real A740 scrub maps the run read/write and zero-fills it; until ported, refuse so the pool falls back. */",
            "IOReturn NativeAdrenoPoolScrub(void *,size_t,bool) {return kIOReturnUnsupported;}",
        ]) + "\n")
        dyn = (X / "src/Adreno740" / "NativeAdrenoHandleIndex.h").read_text().replace("NativeAdrenoHandleIndex", "NativeAdrenoDynHandleIndex").replace("NATIVE_ADRENO_HANDLE_INDEX_H", "NATIVE_ADRENO_DYN_HANDLE_INDEX_H")
        (ring / "NativeAdrenoDynHandleIndex.h").write_text(dyn)
        for name in ("NativeAdrenoVm.h", "NativeAdrenoVm.cpp"):
            t = (ring / name).read_text().replace("NativeAdrenoHandleIndex", "NativeAdrenoDynHandleIndex")
            (ring / name).write_text(t)
        for name in ("GaokunA740Port.inc", "GaokunA740Port.cpp.inc"):
            shutil.copyfile(GPU / name, ring / name)
        h = (ring / "NativeAdrenoVm.h").read_text()
        assert "GaokunCache.h" not in h
        assert h.count("uint32_t maint_pins=0;")==1
        h = h.replace("uint32_t maint_pins=0;", "uint32_t maint_pins=0; bool panelSoftware=false; uint64_t panelUs=0;")
        assert h.count("Mapping *mappings_=nullptr;")==1
        h = h.replace("Mapping *mappings_=nullptr;", "Mapping *mappings_=nullptr; NativeAdrenoMemory *fixedMemories_=nullptr; uint64_t fixedHandles_[4]{}; unsigned fixedCount_=0; NativeAdrenoMemory *scanMemories_=nullptr; uint64_t scanHandles_[2]{}; uint32_t *cacheOrder_=nullptr; unsigned cacheAliases_=0; static constexpr unsigned cacheOrderCount=65536; static constexpr unsigned cacheWords=cacheOrderCount; bool cacheAlias(const NativeAdrenoMemory *, uint32_t self) const;")
        compat = ('#include "GaokunCache.h"\n#include "GaokunPreflight.h"\n'
                  '/* A650 UserClient still uses these ABI names; values from its header. */\n'
                  'enum : uint32_t {NativeAdrenoAbiMaxQueues=8, NativeAdrenoAbiMaxBoBytesShift=28};\n')
        h = compat + h
        end = h.rfind("};")
        adapter = ("    /* gk base-port adapters: A690 scoped-cache path stays off until its semantics are ported. */\n"
                   "    bool cacheIsolated() const; /* gk conservative cache-scope port: prepared index, no alias overlap, no io-coherent mode */\n"
                   "    IOReturn publishMapped(const gkcache::Plan *,bool) {return publishMapped();}\n"
                   "    IOReturn acquireImported(const uint64_t *h,size_t n,bool) {return acquireImported(h,n);}\n"
                   "    /* gk compile-only stubs for A690 extensions not yet ported onto the A740 VM. */\n"
                   "    using PanelCheck=bool (*)(const NativeAdrenoMemory *);\n"
                   "    bool coherentOutput(uint64_t) const; /* migrated: defined in NativeAdrenoVm.cpp on the A740 model */\n"
                   "    IOReturn installCp(const ArmSmmu4KRange *,size_t); /* migrated: adoptFixed + map() in GaokunA740Port.cpp.inc */\n"
                   "    void releaseFixed(); /* experiment: unmaps pinned CP/scan handles and frees their fixed memories before detach */\n"
                   "    bool prepareCacheIndex(); /* out-of-line on purpose: an inline false lets the compiler fold away qualifyData() and its COHD/COHG probes */\n"
                   "    IOReturn installScanPair(); /* migrated: adoptFixed + map() in GaokunA740Port.cpp.inc */\n"
                   "    /* live proofs migrated (panelWc, panelMapping, compositorSource): see GaokunA740Port.inc. */\n"
                   "#include \"GaokunA740Port.inc\"\n")
        assert h.count("~NativeAdrenoVm()=default;")==1
        h = h.replace("~NativeAdrenoVm()=default;", "~NativeAdrenoVm(); /* experiment: releases pinned CP/scan mappings if detach was not called */")
        end = h.rfind("};")
        h = h[:end] + adapter + h[end:]
        (ring / "NativeAdrenoVm.h").write_text(h)
        # First A690 extension migrated for real: coherentOutput on the A740 model (same predicate as its map/enlist coherence).
        c = (ring / "NativeAdrenoVm.cpp").read_text()
        c += "\nbool NativeAdrenoVm::coherentOutput(uint64_t handle) const {\n    if(poisoned_)return false;\n    const Mapping *m=find(handle);\n    return m && coherentMapping(m->writeback);\n}\n"
        mh = "    record->handle=next_handle_++;*handle=record->handle;index_.insert(record->handle,(uint32_t)(record-mappings_));"
        assert c.count(mh)==1
        c = c.replace(mh, "    if(cacheOrder_ && cacheAlias(memory,(uint32_t)(record-mappings_))){record->alias_flags|=4; ++cacheAliases_;}\n" + mh)
        uh = "    *record={};--objects_;\n    while(high_ && !mappings_[high_-1].memory)--high_;result_.complete=true;return kIOReturnSuccess;"
        assert c.count(uh)==1
        c = c.replace(uh, "    if(cacheOrder_ && (record->alias_flags&4)){record->alias_flags&=~4; if(cacheAliases_)--cacheAliases_;}\n" + uh)
        c += (GPU / "GaokunA740Port.cpp.inc").read_text()
        c += "\nNativeAdrenoVm::~NativeAdrenoVm() {if(fixedMemories_ || scanMemories_)releaseFixed();}\n"
        det = "IOReturn NativeAdrenoVm::detach()\n{\n    if(poisoned_ || objects_ || spanCount())return kIOReturnBusy;"
        assert c.count(det)==1
        c = c.replace(det, "IOReturn NativeAdrenoVm::detach()\n{\n    if(!poisoned_)releaseFixed();\n    if(poisoned_ || objects_ || spanCount())return kIOReturnBusy;")
        (ring / "NativeAdrenoVm.cpp").write_text(c)
        m = (ring / "NativeAdrenoMemory.h").read_text()
        mend = m.rfind("};")
        madapter = ("    /* gk base-port stubs: preflight adopt and the pooled flag are not ported; adoptZero refuses (no zero-copy BO). */\n"
                    "    IOReturn allocate(size_t b,unsigned o,bool c,size_t budget,bool pooled) {(void)pooled;return allocate(b,o,c,budget);}\n"
                    "    /* gk fixed-span memory (experiment): wraps one device-owned physical range read-only, no kernel mapping, never zeroed. */\n"
                    "    /* gk fixed-span memory (experiment): wraps one device-owned physical range read-only, no kernel mapping, never zeroed. */\n"
                    "    IOReturn adoptFixed(uint64_t physical,size_t bytes);\n"
                    "    IOReturn adoptZero(const gkpreflight::Ticket &,size_t,unsigned) {return kIOReturnUnsupported;}\n"
                    "    static bool reserveZero(gkpreflight::Ticket &,size_t) {return false;}\n"
                    "    static void cancelZero(const gkpreflight::Ticket &) {}\n"
                    "    /* gk compile-only pool stubs: A740 Memory owns its pool differently; no A690 WC pool is reserved. */\n"
                    "    static IOReturn reservePool(unsigned,size_t) {return kIOReturnNoSpace;}\n"
                    "    static IOReturn writeCombinePool() {return kIOReturnUnsupported;}\n"
                    "    static size_t poolBytes() {return 0;}\n")
        m = '#include "GaokunPreflight.h"\n' + m[:mend] + madapter + m[mend:]
        (ring / "NativeAdrenoMemory.h").write_text(m)
        m = (ring / "NativeAdrenoMemory.h").read_text()
        # gk fixed-span memory adapter definition (kept out of the class: the allocation macros live in the .cpp includes).
        mc = (ring / "NativeAdrenoMemory.cpp").read_text()
        mc += "\nIOReturn NativeAdrenoMemory::adoptFixed(uint64_t physical,size_t bytes) {\n"
        mc += "    if(descriptor_ || grant_ || imported_ || spans_ || quarantined_ || borrowed_ || mapping_)return kIOReturnBusy;\n"
        mc += "    if(!physical || (physical&4095) || !bytes || (bytes&4095))return kIOReturnBadArgument;\n"
        mc += "    spans_=IONewData(NativeAdrenoPhysicalSpan,1);\n"
        mc += "    if(!spans_)return kIOReturnNoMemory;\n"
        mc += "    span_capacity_=span_count_=1;spans_[0]={0,physical,bytes};\n"
        mc += "    mapping_=nullptr;bytes_=bytes;prepared_=true;borrowed_=true;read_only_=true;return kIOReturnSuccess;\n}\n"
        (ring / "NativeAdrenoMemory.cpp").write_text(mc)
    out = [ring / f"NativeAdreno{name}.cpp" for name in names]
    if os.environ.get("A740_PORT_VM") == "1":
        out += [ring / "NativeAdrenoPool.cpp", ring / "NativeAdrenoA740PortGlue.cpp"]
    return out


def accelerator(tree):
    # Use the 26C5035r audited class. device_abi supplies the same three
    # original imports for the two IOAccelerator subclasses only once.
    for name in ("Adreno740", "AdrenoMetal"):
        target = tree / "drivers" / name
        if not target.exists():
            target.symlink_to(U / "drivers" / name)
    env = dict(
        os.environ,
        UNIXNU_XNU_TARGET="macosx",
        UNIXNU_XNU_ARCH="arm64e",
        UNIXNU_IPSW_BUILD="26C5035r",
        UNIXNU_IOS_VERSION="27.0",
    )
    builder = tree / "scripts/build-adreno740-accelerator.py"
    if release_os.ACTIVE:
        env["UNIXNU_IPSW_BUILD"] = release_os.BUILD
        plan = tree / "build/gpu-analysis/ioaccelerator-base-abi-26C62.json"
        plan.parent.mkdir(parents=True, exist_ok=True)
        plan.write_text(release_os.fixture("ioaccelerator-base-abi"))
        text = builder.read_text()
        builder = builder.with_name("gaokun-accelerator.py")
        builder.write_text(text.replace(release_os.BETA, release_os.BUILD))
    sp.run(
        [sys.executable, builder],
        env=env,
        cwd=tree,
        check=True,
    )
    return tree / "build/adreno740-accelerator/NativeAdrenoAccelerator.late.o"