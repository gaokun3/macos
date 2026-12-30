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
            + 'extern "C" void gaokun_frame_trace_submit(uint32_t);\n'
            + 'extern "C" void gaokun_dcvs_notify_submit(void);\n',
        )
        s = s.replace(
            issue,
            issue
            + "\n    if(!status)gaokun_frame_trace_submit(value);"
            + "\n    if(!status){__atomic_store_n(&gk_display_submit,value,__ATOMIC_RELEASE);gaokun_dcvs_notify_submit();}",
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
    old_win = (
        "enum : unsigned {NativeAdrenoMaxClients=4};\n"
        "static const struct {uint64_t start,bytes;} kClientWindows[NativeAdrenoMaxClients]={\n"
        "    {0x20000000ull,0x40000000ull},{0x60000000ull,0x0AAA9000ull},{0x6AAA9000ull,0x0AAA9000ull},{0x75552000ull,0x0AAA9000ull}};"
    )
    new_win = (
        "enum : unsigned {NativeAdrenoMaxClients=12};\n"
        "static const struct {uint64_t start,bytes;} kClientWindows[NativeAdrenoMaxClients]={\n"
        "    {0x20000000ull,0x40000000ull},\n"
        "    {0x60000000ull,0x10000000ull},{0x70108000ull,0x10000000ull},\n"
        "    {0x94000000ull,0x0C000000ull},{0xA0000000ull,0x0C000000ull},{0xAC000000ull,0x0C000000ull},\n"
        "    {0xB8000000ull,0x0C000000ull},{0xC4000000ull,0x0C000000ull},{0xD0000000ull,0x0C000000ull},\n"
        "    {0xDC000000ull,0x0C000000ull},{0xE8000000ull,0x0C000000ull},{0xF4000000ull,0x0C000000ull}};"
    )
    require(old_win in s, "client window table changed")
    s = s.replace(old_win, new_win, 1)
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
extern "C" unsigned gaokun_ttbr_mode(void);
extern "C" IOReturn gaokun_create_process_vm(void **,NativeAdrenoVm **);
extern "C" IOReturn gaokun_destroy_process_vm(void *);
extern "C" void gaokun_quarantine_process_vm(void *);
// Per-process pagetable (gpu-ttbr=1/2): every non-desktop process gets its own
// isolated NativeAdrenoVm + ASID + full 3.5 GiB VA window with no slot cap.
// Legacy gk-apps=1/2: shared-VM fallback with 12 slots.
static bool appTask() {
    if(gaokun_ttbr_mode()!=0) {
        char name[32]={};
        proc_selfname(name,sizeof name);
        if(!name[0] || !strncasecmp(name,"Wallpaper",9) || !strncasecmp(name,"IdleScreen",10) ||
           !strncasecmp(name,"ScreenSaver",11) || !strncasecmp(name,"Aerial",6))return false;
        return true;
    }
    unsigned enabled=0;
    if(!PE_parse_boot_argn("gk-apps",&enabled,sizeof enabled) || (enabled!=1 && enabled!=2))return false;
    char name[32]={};
    proc_selfname(name,sizeof name);
    if(!name[0] || !strncasecmp(name,"Wallpaper",9) || !strncasecmp(name,"IdleScreen",10) ||
       !strncasecmp(name,"ScreenSaver",11) || !strncasecmp(name,"Aerial",6))return false;
    if(enabled==1) {
        static const char *const kSkipPrefixes[]={
            "loginwindow","Assistive","MenuBarAgent","Dock","ControlCenter",
            "NotificationCen","SystemUIServer","Spotlight",
            "WidgetRenderer","CoreServicesUI","TextInput","universalaccess",
            "OSDUIHelper","WindowManager","Siri","com.apple.dock",
            "CursorUIView","avconferenced","com.apple.appkit"
        };
        for(const char *pfx:kSkipPrefixes) {
            if(!strncasecmp(name,pfx,strlen(pfx)))return false;
        }
    }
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
        yield_anchor = "    native_adreno_metal_diag.inflight_since_calls=native_adreno_metal_diag.calls;\n"
        require(code.count(yield_anchor) == 1, "A690 runCore entry changed")
        code = code.replace(
            yield_anchor,
            yield_anchor
            + "    if(method!=NativeAdrenoMethodWaitFence && __atomic_load_n(&connection->yieldHint_,__ATOMIC_ACQUIRE) && __atomic_load_n(&gaokun_scan_waiter,__ATOMIC_ACQUIRE))"
            "(void)gaokun_wait_rotation(&gaokun_scan_waiter,1u,1000u);\n",
            1,
        )
        pub.write_text(
            '#include "GaokunPerProcPace.h"\n'
            'extern "C" void gaokun_display_gate_released(void);\n'
            'extern "C" unsigned gaokun_scan_waiter;\n'
            'extern "C" bool gaokun_wait_rotation(unsigned *,unsigned,unsigned);\n' + code
        )
        run("git", "apply", "--no-index", GPU / "manifest-flex.patch", cwd=ring)
        run("git", "apply", "--no-index", GPU / "wc-frames.patch", cwd=ring)
        # --- Per-Process Pagetable (M1+M2: NativeAdrenoVm + NativeAdrenoSubmit + UserClient + Publish) ---
        # 1) NativeAdrenoVm.h/.cpp: keepStreamsOnFailure(), ttbr0(), invalidateAsid(), removeCp()
        vh = (ring / "NativeAdrenoVm.h").read_text()
        v_mem = '    bool attached_=false,poisoned_=false,distrust_write_combined_=false;'
        require(vh.count(v_mem) == 1, "Vm.h attached_ member changed")
        vh = vh.replace(v_mem, v_mem + "\n    bool fault_streams_=true;", 1)
        v_pub = "    IOReturn detach();"
        require(vh.count(v_pub) == 1, "Vm.h detach() changed")
        vh = vh.replace(v_pub, (
            "    void keepStreamsOnFailure() {fault_streams_=false;}\n"
            "    uint64_t ttbr0() const {return regions_[0].state && context_?"
            "regions_[0].state->tables.root_physical|(uint64_t(context_->asid)<<48):0;}\n"
            "    IOReturn removeCp();\n"
            "    IOReturn invalidateAsid();\n"
            "    IOReturn detach();"
        ), 1)
        (ring / "NativeAdrenoVm.h").write_text(vh)

        vc = (ring / "NativeAdrenoVm.cpp").read_text()
        v_fail = "    result_.quarantine=ArmSmmu4KFaultStreams(&io_,streams_,&routes);"
        require(vc.count(v_fail) == 1, "Vm.cpp fail() changed")
        vc = vc.replace(v_fail, "    result_.quarantine=fault_streams_?ArmSmmu4KFaultStreams(&io_,streams_,&routes):ArmSmmu4KSuccess;", 1)
        (ring / "NativeAdrenoVm.cpp").write_text(vc)

        # 2) NativeAdrenoSubmit.h/.cpp: per-job VM, table_vm_, ensureTable(gpu-ttbr=2/1), forgetVm()
        sh = (ring / "NativeAdrenoSubmit.h").read_text()
        require("} jobs_[8];" in sh, "Submit.h jobs_[8] changed")
        sh = sh.replace("} jobs_[8];", "} jobs_[32];", 1)
        j_anc = "        bool scoped=false;"
        require(sh.count(j_anc) == 1, "Submit.h Job::scoped changed")
        sh = sh.replace(j_anc, "        bool scoped=false;\n        NativeAdrenoVm *vm=nullptr;", 1)
        vm_anc = "    NativeAdrenoVm *vm_=nullptr;"
        require(sh.count(vm_anc) == 1, "Submit.h vm_ changed")
        sh = sh.replace(vm_anc, "    NativeAdrenoVm *vm_=nullptr;\n    NativeAdrenoVm *table_vm_=nullptr;", 1)
        sub_sig = "    IOReturn submit(const NativeAdrenoSubmitBuffer *,size_t,uint32_t queue,\n        uint32_t *fence,const gkcache::Plan *plan=nullptr);"
        require(sh.count(sub_sig) == 1, "Submit.h submit sig changed")
        sh = sh.replace(sub_sig, (
            "    IOReturn ensureTable(NativeAdrenoVm *target,const NativeAdrenoRingClock *clock,bool immediate=false);\n"
            "    bool forgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock);\n"
            "    IOReturn submit(const NativeAdrenoSubmitBuffer *,size_t,uint32_t queue,\n"
            "        uint32_t *fence,const gkcache::Plan *plan=nullptr,NativeAdrenoVm *jobVm=nullptr,const NativeAdrenoRingClock *clock=nullptr);"
        ), 1)
        (ring / "NativeAdrenoSubmit.h").write_text(sh)

        sc = (ring / "NativeAdrenoSubmit.cpp").read_text()
        inc_io = '#include <IOKit/IOLib.h>\n'
        require(sc.count(inc_io) == 1, "Submit.cpp IOLib include changed")
        sc = sc.replace(inc_io, inc_io + 'extern "C" unsigned gaokun_ttbr_mode(void);\nextern "C" IOReturn gaokun_write_ttbr0(uint64_t);\nextern "C" void gaokun_perproc_note_submit(void);\n', 1)
        require("SubmitMaxJobs=8," in sc, "Submit.cpp SubmitMaxJobs=8 changed")
        sc = sc.replace("SubmitMaxJobs=8,", "SubmitMaxJobs=32,", 1)
        att_anc = "    vm_=vm;ring_=ring;attached_=true;stats_={};"
        require(sc.count(att_anc) == 1, "Submit.cpp attach changed")
        sc = sc.replace(att_anc, "    vm_=vm;table_vm_=vm;ring_=ring;attached_=true;stats_={};", 1)

        rel_old = (
            "IOReturn NativeAdrenoSubmit::release(Job &job)\n{\n"
            "    IOReturn status=kIOReturnSuccess;\n"
            "    for(size_t i=0;i<job.count;++i) {\n"
            "        IOReturn retired=vm_->retireJobAfterCompletion(job.handles[i]);\n"
            "        if(retired)status=retired;else ++stats_.references_retired;\n"
            "    }\n"
            "    if(status)return poison();\n"
            "    // g.lock keeps mappings live until this returns. A new alias or client\n"
            "    // since submission invalidates the optimization, never the full pass.\n"
            "    const bool scoped=job.scoped && vm_->cacheScopedReady() && gkcache::singleClient(vm_);\n"
            "    if(vm_->acquireImported(scoped?job.handles:nullptr,job.count,\n"
            "            scoped && gkcache::knownOwners(gkcache::stats,jobs_)))return poison();\n"
            "    job={};return kIOReturnSuccess;\n}"
        )
        rel_new = (
            "IOReturn NativeAdrenoSubmit::ensureTable(NativeAdrenoVm *target,const NativeAdrenoRingClock *clock,bool immediate)\n{\n"
            "    if(!attached_ || poisoned_)return kIOReturnNotReady;\n"
            "    if(!target)target=vm_;\n"
            "    if(target==table_vm_)return kIOReturnSuccess;\n"
            "    const unsigned mode=gaokun_ttbr_mode();\n"
            "    if(!mode)return kIOReturnSuccess;\n"
            "    const uint64_t ttbr=target->ttbr0();\n"
            "    if(!ttbr)return kIOReturnNotReady;\n"
            "    if(mode==2u) {\n"
            "        ring_->useTable(ttbr);\n"
            "        if(immediate) {\n"
            "            const uint32_t nop=0x70108000u;\n"
            "            uint32_t f=0;\n"
            "            const IOReturn st=ring_->submitFramed(&nop,1,&f);\n"
            "            if(st)return st;\n"
            "        }\n"
            "        table_vm_=target;\n"
            "        return kIOReturnSuccess;\n"
            "    }\n"
            "    if(clock) {\n"
            "        const IOReturn w=waitAll(clock,2000000);\n"
            "        if(w)return w;\n"
            "    }\n"
            "    const IOReturn wr=gaokun_write_ttbr0(ttbr);\n"
            "    if(wr)return wr;\n"
            "    ring_->tableInstalled(ttbr);\n"
            "    table_vm_=target;\n"
            "    return kIOReturnSuccess;\n"
            "}\n"
            "bool NativeAdrenoSubmit::forgetVm(NativeAdrenoVm *vm,const NativeAdrenoRingClock *clock)\n{\n"
            "    if(!vm || vm==vm_ || table_vm_!=vm)return true;\n"
            "    if(ensureTable(vm_,clock,true)!=kIOReturnSuccess)return false;\n"
            "    if(clock && ring_->wait(ring_->lastSubmitted(),clock,500000,nullptr)!=NativeAdrenoRingFenceComplete)return false;\n"
            "    return true;\n"
            "}\n"
            "IOReturn NativeAdrenoSubmit::release(Job &job)\n{\n"
            "    NativeAdrenoVm *avm=job.vm?job.vm:vm_;\n"
            "    const bool isolated=(avm!=vm_);\n"
            "    IOReturn status=kIOReturnSuccess;\n"
            "    for(size_t i=0;i<job.count;++i) {\n"
            "        IOReturn retired=avm->retireJobAfterCompletion(job.handles[i]);\n"
            "        if(retired)status=retired;else ++stats_.references_retired;\n"
            "    }\n"
            "    if(status) {if(isolated){job={};return kIOReturnSuccess;}return poison();}\n"
            "    const bool scoped=job.scoped && avm->cacheScopedReady() && gkcache::singleClient(avm);\n"
            "    struct VmPins { const decltype(jobs_) &jobs; const NativeAdrenoVm *vm; const Job *retiring; };\n"
            "    const VmPins vp{jobs_,avm,&job};\n"
            "    const gkcache::PinLookup otherPins{&vp,[](const void *c,uint64_t h) {\n"
            "        const auto &v=*static_cast<const VmPins *>(c);\n"
            "        return gkcache::countVmJobPins(v.jobs,v.vm,h,v.retiring);\n"
            "    }};\n"
            "    if(avm->acquireImported(scoped?job.handles:nullptr,job.count,\n"
            "            scoped && gkcache::knownOwners(gkcache::stats,jobs_),otherPins)) {\n"
            "        if(isolated){job={};return kIOReturnSuccess;}\n"
            "        return poison();\n"
            "    }\n"
            "    job={};return kIOReturnSuccess;\n}"
        )
        require(rel_old in sc, "Submit.cpp release() changed")
        sc = sc.replace(rel_old, rel_new, 1)

        sub_head_old = (
            "IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,\n"
            "    uint32_t queue,uint32_t *fence,const gkcache::Plan *plan)\n{"
        )
        sub_head_new = (
            "IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,\n"
            "    uint32_t queue,uint32_t *fence,const gkcache::Plan *plan,NativeAdrenoVm *jobVm,const NativeAdrenoRingClock *clock)\n{\n"
            "    NativeAdrenoVm *avm=jobVm?jobVm:vm_;\n"
            "    if(!avm || avm->poisoned())return kIOReturnNotReady;"
        )
        require(sub_head_old in sc, "Submit.cpp submit() header changed")
        # Replace vm_-> inside submit() body with avm->
        s_start = sc.index(sub_head_old)
        s_end = sc.index("IOReturn NativeAdrenoSubmit::retireCompleted()", s_start)
        sub_body = sc[s_start:s_end]
        sub_body = sub_body.replace(sub_head_old, sub_head_new, 1)
        sub_body = sub_body.replace("vm_->", "avm->")
        pm_anc = "    IOReturn status=avm->publishMapped(plan,scoped && gkcache::knownOwners(gkcache::stats,jobs_));"
        require(sub_body.count(pm_anc) == 1, "Submit.cpp publishMapped anchor changed")
        sub_body = sub_body.replace(pm_anc, (
            "    struct VmPins { const decltype(jobs_) &jobs; const NativeAdrenoVm *vm; };\n"
            "    const VmPins vp{jobs_,avm};\n"
            "    const gkcache::PinLookup otherPins{&vp,[](const void *c,uint64_t h) {\n"
            "        const auto &v=*static_cast<const VmPins *>(c);\n"
            "        return gkcache::countVmJobPins(v.jobs,v.vm,h);\n"
            "    }};\n"
            "    IOReturn status=avm->publishMapped(plan,scoped && gkcache::knownOwners(gkcache::stats,jobs_),otherPins);"
        ), 1)
        # Before ring_->submitFramed, switch table to avm!
        rf_anc = "    status=ring_->submitFramed(words,word_count,&value);"
        require(sub_body.count(rf_anc) == 1, "Submit.cpp submitFramed anchor changed")
        sub_body = sub_body.replace(rf_anc, (
            "    if(avm!=vm_)gaokun_perproc_note_submit();\n"
            "    status=ensureTable(avm,clock,false);\n"
            "    if(!status)status=ring_->submitFramed(words,word_count,&value);"
        ), 1)
        # Store job->vm = avm when recording active job
        jn_anc = "job->active=true;job->vm_next=avm->nextHandle();"
        require(sub_body.count(jn_anc) >= 1, "Submit.cpp job->active anchor changed")
        sub_body = sub_body.replace(jn_anc, "job->active=true;job->vm=avm;job->vm_next=avm->nextHandle();")
        sc = sc[:s_start] + sub_body + sc[s_end:]
        (ring / "NativeAdrenoSubmit.cpp").write_text(sc)

        # 3) NativeAdrenoUserClient.cpp: pass vm_, clock to submit_->submit(...)
        uc = (ring / "NativeAdrenoUserClient.cpp").read_text()
        uc_call = "        queue_base_+static_cast<uint32_t>(request->queue),&fence,plan);"
        require(uc.count(uc_call) == 1, "UserClient.cpp submit call changed")
        uc = uc.replace(uc_call, "        queue_base_+static_cast<uint32_t>(request->queue),&fence,plan,vm_,clock);", 1)
        (ring / "NativeAdrenoUserClient.cpp").write_text(uc)

        # 4) NativeAdrenoPublish.cpp: unlimited per-process VMs when gaokun_ttbr_mode() != 0
        pc = pub.read_text()
        fld_anc = "    unsigned slot_=NativeAdrenoMaxClients;"
        require(pc.count(fld_anc) == 1, "Publish.cpp slot_ field changed")
        pc = pc.replace(fld_anc, (
            "    unsigned slot_=NativeAdrenoMaxClients;\n"
            "    void *procVm_=nullptr;\n"
            "    NativeAdrenoVm *procVmObj_=nullptr;\n"
            "    bool perProc_=false;\n"
            "    bool yieldHint_=false;"
        ), 1)

        mnt_old = (
            "    unsigned slot=NativeAdrenoMaxClients;\n"
            "    if(kernel)slot=g.kernel_client?NativeAdrenoMaxClients:0;\n"
            "    else {\n"
            '        if(!strncmp(name_,"WindowServer",sizeof name_) && !g.slots[0])slot=0;\n'
            "        for(unsigned i=1;slot==NativeAdrenoMaxClients && i<NativeAdrenoMaxClients;++i)if(!g.slots[i])slot=i;\n"
            "    }\n"
            "    const IOReturn opened=slot<NativeAdrenoMaxClients?core->open(NativeAdrenoAbiVersion,g.vm,g.submit,g.ring,g.input_bits,g.output_bits):kIOReturnNoSpace;"
        )
        mnt_new = (
            "    unsigned slot=NativeAdrenoMaxClients;\n"
            "    const bool isolated=gaokun_ttbr_mode()!=0;\n"
            "    const bool wantPerProc=!kernel && strncmp(name_,\"WindowServer\",sizeof name_)!=0 && isolated;\n"
            "    void *pHandle=nullptr;\n"
            "    NativeAdrenoVm *targetVm=g.vm;\n"
            "    uint32_t qBase=0;\n"
            "    uint64_t wStart=0,wBytes=0;\n"
            "    IOReturn opened=kIOReturnNoSpace;\n"
            "    if(wantPerProc) {\n"
            "        opened=gaokun_create_process_vm(&pHandle,&targetVm);\n"
            "        if(opened==kIOReturnSuccess) {\n"
            "            static uint32_t nextProcIdx=NativeAdrenoMaxClients;\n"
            "            qBase=(nextProcIdx++)*NativeAdrenoAbiMaxQueues;\n"
            "            wStart=0x20000000ull;wBytes=0xE0000000ull;\n"
            "            opened=core->open(NativeAdrenoAbiVersion,targetVm,g.submit,g.ring,g.input_bits,g.output_bits);\n"
            "            if(opened!=kIOReturnSuccess) {(void)gaokun_destroy_process_vm(pHandle);pHandle=nullptr;}\n"
            "        }\n"
            "    } else {\n"
            "        if(kernel)slot=g.kernel_client?NativeAdrenoMaxClients:0;\n"
            "        else {\n"
            '            if(!strncmp(name_,"WindowServer",sizeof name_) && !g.slots[0])slot=0;\n'
            "            // CB0 slots 1 and 2 overlap the expanded compositor aperture.\n"
            "            for(unsigned i=isolated?3:1;slot==NativeAdrenoMaxClients && i<NativeAdrenoMaxClients;++i)\n"
            "                if(!g.slots[i])slot=i;\n"
            "        }\n"
            "        if(slot<NativeAdrenoMaxClients) {\n"
            "            qBase=slot*NativeAdrenoAbiMaxQueues;\n"
            "            wStart=kClientWindows[slot].start;wBytes=kClientWindows[slot].bytes;\n"
            "            if(!kernel && slot==0) {\n"
            "                const bool dedicated=isolated && !g.slots[1] && !g.slots[2];\n"
            "                wStart=gkproof::frameBase;\n"
            "                wBytes=gkproof::windowEnd(dedicated)-wStart;\n"
            "            }\n"
            "            opened=core->open(NativeAdrenoAbiVersion,g.vm,g.submit,g.ring,g.input_bits,g.output_bits);\n"
            "        }\n"
            "    }"
        )
        require(mnt_old in pc, "Publish.cpp mount() slot block changed")
        pc = pc.replace(mnt_old, mnt_new, 1)

        scope_old = (
            "        const IOReturn scoped=kernel?core->setScope(0,0,0):core->setScope(slot*NativeAdrenoAbiMaxQueues,kClientWindows[slot].start,kClientWindows[slot].bytes);\n"
            "        if(scoped==kIOReturnSuccess) {\n"
            "            core_=core;core=nullptr;slot_=slot;kernel_=kernel;live_=true;ok=true;\n"
            "            if(kernel)g.kernel_client=true;else g.slots[slot]=true;"
        )
        scope_new = (
            "        const IOReturn scoped=kernel?core->setScope(0,0,0):core->setScope(qBase,wStart,wBytes);\n"
            "        if(scoped==kIOReturnSuccess) {\n"
            "            if(!kernel && slot==0)__atomic_store_n(&gkproof::activeEnd,wStart+wBytes,__ATOMIC_RELEASE);\n"
            "            core_=core;core=nullptr;slot_=slot;kernel_=kernel;perProc_=wantPerProc;__atomic_store_n(&yieldHint_,wantPerProc,__ATOMIC_RELEASE);procVm_=pHandle;procVmObj_=targetVm;live_=true;ok=true;\n"
            "            if(kernel)g.kernel_client=true;else if(!wantPerProc)g.slots[slot]=true;"
        )
        require(scope_old in pc, "Publish.cpp setScope block changed")
        pc = pc.replace(scope_old, scope_new, 1)

        close_old = "            if(kernel_)g.kernel_client=false;else if(slot_<NativeAdrenoMaxClients)g.slots[slot_]=false;"
        close_new = (
            "            if(kernel_)g.kernel_client=false;\n"
            "            else if(perProc_) {\n"
            "                const bool switchedOff=!g.submit || g.submit->forgetVm(procVmObj_,&g.clock);\n"
            "                if(!switchedOff)gaokun_quarantine_process_vm(procVm_);\n"
            "                else (void)gaokun_destroy_process_vm(procVm_);\n"
            "                procVm_=nullptr;procVmObj_=nullptr;perProc_=false;\n"
            "            } else if(slot_<NativeAdrenoMaxClients)g.slots[slot_]=false;"
        )
        require(close_old in pc, "Publish.cpp clientClose block changed")
        pc = pc.replace(close_old, close_new, 1)
        pace_old = (
            "        if(connection->live_ && !connection->draining_ && (method==NativeAdrenoMethodSubmit ||\n"
            "           method==gkcache::method || method==gkcache::flexMethod))\n"
            "            gkcache::beforeSubmit();\n"
            "        bool handled=false;"
        )
        pace_new = (
            "        bool handled=false;\n"
            "        if(method==NativeAdrenoMethodSubmit ||\n"
            "           method==gkcache::method || method==gkcache::flexMethod) {\n"
            "            if(!connection->live_ || connection->draining_) {\n"
            "                status=kIOReturnNotReady;\n"
            "                handled=true;\n"
            "            } else if(connection->perProc_ && g.ring && g.submit && g.clock.now_us) {\n"
            "                const auto ready=[&]() {\n"
            "                    return connection->live_ && !connection->draining_ &&\n"
            "                           !g.ring->poisoned() && !g.submit->poisoned() &&\n"
            "                           (!g.vm || !g.vm->poisoned()) &&\n"
            "                           (!connection->procVmObj_ || !connection->procVmObj_->poisoned());\n"
            "                };\n"
            "                const auto paced=gkpace::throttleForeign(\n"
            "                    [&]() {return g.clock.now_us(g.clock.cookie);},\n"
            "                    [&](uint32_t &epoch) {\n"
            "                        if(!ready())return gkpace::Probe::Abort;\n"
            "                        gkcache::beforeSubmit();\n"
            "                        if(!ready())return gkpace::Probe::Abort;\n"
            "                        epoch=gaokun_flush_epoch();\n"
            "                        uint32_t done=0;\n"
            "                        if(g.ring->fenceValue(&done)!=kIOReturnSuccess)return gkpace::Probe::Abort;\n"
            "                        return gkpace::ringBusy(done,g.ring->lastSubmitted())?\n"
            "                               gkpace::Probe::Busy:gkpace::Probe::Idle;\n"
            "                    },\n"
            "                    [&](uint32_t epoch,uint32_t left) {\n"
            "                        IOLockUnlock(g.lock);\n"
            "                        gaokun_display_gate_released();\n"
            "                        const bool slept=gaokun_await_flush(epoch,left);\n"
            "                        if(slept && __atomic_load_n(&gaokun_scan_waiter,__ATOMIC_ACQUIRE))\n"
            "                            (void)gaokun_wait_rotation(&gaokun_scan_waiter,1u,1000u);\n"
            "                        IOLockLock(g.lock);\n"
            "                        return slept;\n"
            "                    });\n"
            "                // BudgetExhausted / CannotSleep intentionally fall through as a\n"
            "                // forward-progress escape hatch once ready() is re-verified under g.lock.\n"
            "                if(paced.status==gkpace::Status::Aborted || !ready()) {\n"
            "                    status=kIOReturnNotReady;\n"
            "                    handled=true;\n"
            "                }\n"
            "            } else {\n"
            "                gkcache::beforeSubmit();\n"
            "                if(!connection->live_ || connection->draining_) {\n"
            "                    status=kIOReturnNotReady;\n"
            "                    handled=true;\n"
            "                }\n"
            "            }\n"
            "        }"
        )
        require(pc.count(pace_old) == 1, "Publish.cpp beforeSubmit anchor changed")
        pc = pc.replace(pace_old, pace_new, 1)

        # --- Per-Process GPU Accounting (S1-a: IOUserClientCreator + OSSerializer AppUsage + coalition gpu_time) ---
        # 5) NativeAdrenoSubmit.h/.cpp: non-overlapping RingTimeline + FIFO retireCompleted() + detachAccounting()
        sh = (ring / "NativeAdrenoSubmit.h").read_text()
        sh_inc = '#include "NativeAdrenoVm.h"'
        require(sh.count(sh_inc) == 1, "Submit.h Vm include changed")
        sh = sh.replace(sh_inc, sh_inc + '\n#include "GaokunGpuAppUsage.h"', 1)
        sh_job = "        NativeAdrenoVm *vm=nullptr;"
        require(sh.count(sh_job) == 1, "Submit.h Job::vm changed")
        sh = sh.replace(sh_job, (
            "        NativeAdrenoVm *vm=nullptr;\n"
            "        uint64_t submit_ns=0;\n"
            "        gaokun::appusage::ClientSlot *accounting=nullptr;\n"
            "        uint64_t accounting_gen=0;"
        ), 1)
        sh_tvm = "    NativeAdrenoVm *table_vm_=nullptr;"
        require(sh.count(sh_tvm) == 1, "Submit.h table_vm_ changed")
        sh = sh.replace(sh_tvm, (
            "    NativeAdrenoVm *table_vm_=nullptr;\n"
            "    gaokun::appusage::RingTimeline timeline_{};"
        ), 1)
        sh_sub = (
            "    IOReturn submit(const NativeAdrenoSubmitBuffer *,size_t,uint32_t queue,\n"
            "        uint32_t *fence,const gkcache::Plan *plan=nullptr,NativeAdrenoVm *jobVm=nullptr,const NativeAdrenoRingClock *clock=nullptr);"
        )
        require(sh.count(sh_sub) == 1, "Submit.h per-proc submit sig changed")
        sh = sh.replace(sh_sub, (
            "    IOReturn retireUpTo(uint32_t completedFence);\n"
            "    void detachAccounting(const gaokun::appusage::ClientSlot *acct,uint64_t gen) {\n"
            "        for(auto &j:jobs_)if(j.accounting==acct && j.accounting_gen==gen){j.accounting=nullptr;j.accounting_gen=0;}\n"
            "    }\n"
            "    IOReturn submit(const NativeAdrenoSubmitBuffer *,size_t,uint32_t queue,\n"
            "        uint32_t *fence,const gkcache::Plan *plan=nullptr,NativeAdrenoVm *jobVm=nullptr,const NativeAdrenoRingClock *clock=nullptr,\n"
            "        gaokun::appusage::ClientSlot *acct=nullptr,uint64_t acctGen=0);"
        ), 1)
        (ring / "NativeAdrenoSubmit.h").write_text(sh)

        sc = (ring / "NativeAdrenoSubmit.cpp").read_text()
        sc_inc = 'extern "C" void gaokun_perproc_note_submit(void);\n'
        require(sc.count(sc_inc) == 1, "Submit.cpp perproc include changed")
        sc = sc.replace(sc_inc, (
            sc_inc
            + "#include <kern/clock.h>\n"
            + 'extern "C" bool gaokun_flush_lookup_fence(uint32_t,uint32_t *,uint64_t *);\n'
        ), 1)
        sc_sub_hdr = (
            "IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,\n"
            "    uint32_t queue,uint32_t *fence,const gkcache::Plan *plan,NativeAdrenoVm *jobVm,const NativeAdrenoRingClock *clock)\n{"
        )
        require(sc.count(sc_sub_hdr) == 1, "Submit.cpp per-proc submit header changed")
        sc = sc.replace(sc_sub_hdr, (
            "IOReturn NativeAdrenoSubmit::submit(const NativeAdrenoSubmitBuffer *buffers,size_t count,\n"
            "    uint32_t queue,uint32_t *fence,const gkcache::Plan *plan,NativeAdrenoVm *jobVm,const NativeAdrenoRingClock *clock,\n"
            "    gaokun::appusage::ClientSlot *acct,uint64_t acctGen)\n{"
        ), 1)
        sc_kick = "    if(!status)status=ring_->submitFramed(words,word_count,&value);"
        require(sc.count(sc_kick) == 1, "Submit.cpp submitFramed kick anchor changed")
        sc = sc.replace(sc_kick, (
            "    uint64_t submitNs=0;\n"
            "    if(!status) {\n"
            "        absolutetime_to_nanoseconds(mach_absolute_time(),&submitNs);\n"
            "        status=ring_->submitFramed(words,word_count,&value);\n"
            "    }"
        ), 1)
        sc_job_ok = "    job->count=handle_count;job->fence=value;job->queue=queue;job->active=true;job->vm=avm;job->vm_next=avm->nextHandle();"
        require(sc.count(sc_job_ok) == 1, "Submit.cpp job record anchor changed")
        sc = sc.replace(sc_job_ok, (
            sc_job_ok + "\n"
            "    job->submit_ns=submitNs;job->accounting=acct;job->accounting_gen=acctGen;"
        ), 1)
        sc_wait_nojob_old = (
            "        if(passed==NativeAdrenoRingFenceTimeout) {\n"
            "            ++stats_.timeouts;\n"
            "            native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;\n"
            "            native_adreno_fence_wait[4]=ring_->lastSubmitted();native_adreno_fence_wait[5]=ring_->completedFence();\n"
            "            noteStall(observed,clock);\n"
            "            return kIOReturnTimeout;\n"
            "        }\n"
            "        return kIOReturnSuccess;\n"
            "    }"
        )
        sc_wait_nojob_new = (
            "        if(passed==NativeAdrenoRingFenceTimeout) {\n"
            "            ++stats_.timeouts;\n"
            "            native_adreno_fence_wait[1]=native_adreno_fence_wait[1]+1;native_adreno_fence_wait[2]=fence;native_adreno_fence_wait[3]=observed;\n"
            "            native_adreno_fence_wait[4]=ring_->lastSubmitted();native_adreno_fence_wait[5]=ring_->completedFence();\n"
            "            noteStall(observed,clock);\n"
            "            return kIOReturnTimeout;\n"
            "        }\n"
            "        return retireUpTo(observed?observed:fence);\n"
            "    }"
        )
        require(sc.count(sc_wait_nojob_old) == 1, "Submit.cpp wait(!job) anchor changed")
        sc = sc.replace(sc_wait_nojob_old, sc_wait_nojob_new, 1)
        sc_wait_job_old = (
            "    IOReturn status=release(*job);\n"
            "    if(status)return status;\n"
            "    ++stats_.completed;\n"
            "    return kIOReturnSuccess;\n}"
        )
        sc_wait_job_new = "    return retireUpTo(observed?observed:fence);\n}"
        require(sc.count(sc_wait_job_old) == 1, "Submit.cpp wait(job) anchor changed")
        sc = sc.replace(sc_wait_job_old, sc_wait_job_new, 1)
        sc_retire_old = (
            "IOReturn NativeAdrenoSubmit::retireCompleted()\n{\n"
            "    if(!attached_ || poisoned_)return kIOReturnNotReady;\n"
            "    for(auto &job:jobs_) {\n"
            "        if(!job.active)continue;\n"
            "        const NativeAdrenoRingFence state=ring_->observeFence(job.fence,nullptr,0,nullptr);\n"
            "        if(state==NativeAdrenoRingFencePoisoned)return poison();\n"
            "        if(state!=NativeAdrenoRingFenceComplete)continue;\n"
            "        const IOReturn status=release(job);\n"
            "        if(status)return status;\n"
            "        ++stats_.completed;\n"
            "    }\n"
            "    return kIOReturnSuccess;\n}"
        )
        sc_retire_new = (
            "IOReturn NativeAdrenoSubmit::retireUpTo(uint32_t completedFence)\n{\n"
            "    constexpr size_t kCap=sizeof(jobs_)/sizeof(jobs_[0]);\n"
            "    Job *ready[kCap]{};\n"
            "    size_t n=0;\n"
            "    for(auto &j:jobs_) {\n"
            "        if(j.active && gaokun::appusage::fenceAtOrBefore(j.fence,completedFence))ready[n++]=&j;\n"
            "    }\n"
            "    if(!n)return kIOReturnSuccess;\n"
            "    for(size_t i=1;i<n;++i) {\n"
            "        Job *key=ready[i]; size_t k=i;\n"
            "        while(k>0 && gaokun::appusage::fenceBefore(key->fence,ready[k-1]->fence)){ready[k]=ready[k-1];--k;}\n"
            "        ready[k]=key;\n"
            "    }\n"
            "    gaokun::appusage::RetireEntry batch[kCap]{};\n"
            "    for(size_t i=0;i<n;++i) {\n"
            "        Job *j=ready[i];\n"
            "        gaokun::appusage::RetireEntry &e=batch[i];\n"
            "        e.slot=j->accounting; e.gen=j->accounting_gen;\n"
            "        e.fence=j->fence; e.submitNs=j->submit_ns;\n"
            "        uint32_t recFence=0u; uint64_t recTicks=0ULL;\n"
            "        if(gaokun_flush_lookup_fence(j->fence,&recFence,&recTicks) && recTicks) {\n"
            "            uint64_t recNs=0; absolutetime_to_nanoseconds(recTicks,&recNs);\n"
            "            e.stampFence=recFence; e.stampNs=recNs; e.hasStamp=true;\n"
            "        }\n"
            "    }\n"
            "    uint64_t nowNs=0;\n"
            "    absolutetime_to_nanoseconds(mach_absolute_time(),&nowNs);\n"
            "    size_t released=0;\n"
            "    IOReturn err=kIOReturnSuccess;\n"
            "    for(size_t i=0;i<n;++i) {\n"
            "        const IOReturn status=release(*ready[i]);\n"
            "        if(status){err=status;break;}\n"
            "        ++stats_.completed;\n"
            "        ++released;\n"
            "    }\n"
            "    if(released)timeline_.retireBatch(batch,released,nowNs);\n"
            "    return err;\n"
            "}\n"
            "IOReturn NativeAdrenoSubmit::retireCompleted()\n{\n"
            "    if(!attached_ || poisoned_)return kIOReturnNotReady;\n"
            "    Job *oldest=nullptr;\n"
            "    for(auto &job:jobs_)if(job.active && (!oldest || gaokun::appusage::fenceBefore(job.fence,oldest->fence)))oldest=&job;\n"
            "    if(!oldest)return kIOReturnSuccess;\n"
            "    uint32_t observed=0;\n"
            "    const NativeAdrenoRingFence state=ring_->observeFence(oldest->fence,nullptr,0,&observed);\n"
            "    if(state==NativeAdrenoRingFencePoisoned)return poison();\n"
            "    if(state!=NativeAdrenoRingFenceComplete)return kIOReturnSuccess;\n"
            "    return retireUpTo(observed?observed:oldest->fence);\n}"
        )
        require(sc.count(sc_retire_old) == 1, "Submit.cpp retireCompleted changed")
        sc = sc.replace(sc_retire_old, sc_retire_new, 1)
        (ring / "NativeAdrenoSubmit.cpp").write_text(sc)

        # 6) NativeAdrenoUserClient.h/.cpp: wire ClientLedger & activeQueueCount
        uch = (ring / "NativeAdrenoUserClient.h").read_text()
        uch_inc = '#include "NativeAdrenoSubmit.h"'
        require(uch.count(uch_inc) == 1, "UserClient.h Submit include changed")
        uch = uch.replace(uch_inc, uch_inc + '\n#include "GaokunGpuAppUsage.h"', 1)
        uch_mem = "    const NativeAdrenoAbiDeviceInfo *info_=nullptr;"
        require(uch.count(uch_mem) == 1, "UserClient.h info_ member changed")
        uch = uch.replace(uch_mem, (
            uch_mem + "\n    gaokun::appusage::ClientSlot *accounting_=nullptr;\n    uint64_t accounting_gen_=0;"
        ), 1)
        uch_pub = "    IOReturn attachDeviceInfo(const NativeAdrenoAbiDeviceInfo *);"
        require(uch.count(uch_pub) == 1, "UserClient.h attachDeviceInfo changed")
        uch = uch.replace(uch_pub, (
            uch_pub + "\n"
            "    void attachAccounting(gaokun::appusage::ClientSlot *acct,uint64_t gen) {accounting_=acct;accounting_gen_=gen;}\n"
            "    uint32_t activeQueueCount() const {uint32_t n=0;for(const auto &q:queues_)if(q.active)++n;return n?n:1u;}"
        ), 1)
        (ring / "NativeAdrenoUserClient.h").write_text(uch)

        uc = (ring / "NativeAdrenoUserClient.cpp").read_text()
        uc_close = "info_=nullptr;"
        require(uc.count(uc_close) == 1, "UserClient.cpp close info_ changed")
        uc = uc.replace(uc_close, "info_=nullptr;accounting_=nullptr;accounting_gen_=0;", 1)
        uc_sub = "queue_base_+static_cast<uint32_t>(request->queue),&fence,plan,vm_,clock);"
        require(uc.count(uc_sub) == 1, "UserClient.cpp per-proc submit call changed")
        uc = uc.replace(uc_sub, "queue_base_+static_cast<uint32_t>(request->queue),&fence,plan,vm_,clock,accounting_,accounting_gen_);", 1)
        uc_cq = "        queues_[i]={static_cast<uint32_t>(i),true};\n        reply->queue=i;"
        require(uc.count(uc_cq) == 1, "UserClient.cpp createQueue changed")
        uc = uc.replace(uc_cq, (
            "        queues_[i]={static_cast<uint32_t>(i),true};\n"
            "        if(accounting_)accounting_->ledger.setQueueCount(activeQueueCount());\n"
            "        reply->queue=i;"
        ), 1)
        uc_dq = "    queue={};\n    return kIOReturnSuccess;"
        require(uc.count(uc_dq) == 1, "UserClient.cpp closeQueue changed")
        uc = uc.replace(uc_dq, (
            "    queue={};\n"
            "    if(accounting_)accounting_->ledger.setQueueCount(activeQueueCount());\n"
            "    return kIOReturnSuccess;"
        ), 1)
        (ring / "NativeAdrenoUserClient.cpp").write_text(uc)

        # 7) NativeAdrenoPublish.cpp: IOUserClientCreator + immortal-pool OSSerializer AppUsage + owner-task ml_gpu_stat_update
        pc_hdr = '#include "NativeAdrenoUserClient.h"\n'
        require(pc.count(pc_hdr) == 1, "Publish.cpp UserClient include changed")
        pc = pc.replace(pc_hdr, (
            pc_hdr
            + '#include "GaokunGpuAppUsage.h"\n'
            + "#include <libkern/c++/OSArray.h>\n"
            + "#include <libkern/c++/OSDictionary.h>\n"
            + "#include <libkern/c++/OSNumber.h>\n"
            + "#include <libkern/c++/OSSerialize.h>\n"
            + "#include <libkern/c++/OSString.h>\n"
            + 'extern "C" int proc_selfpid(void);\n'
            + 'extern "C" boolean_t PE_parse_boot_argn(const char *,void *,int);\n'
            + 'extern "C" void ml_gpu_stat_update(uint64_t);\n'
            + "static gaokun::appusage::LedgerPool gAppUsagePool{};\n"
            + "static bool gkGpuStatEnabled() {\n"
            + "    static uint32_t state=0u;\n"
            + "    uint32_t s=__atomic_load_n(&state,__ATOMIC_RELAXED);\n"
            + "    if(!s) {\n"
            + '        unsigned en=1u; (void)PE_parse_boot_argn("gk-gpustat",&en,sizeof(en));\n'
            + "        s=en?2u:1u;\n"
            + "        __atomic_store_n(&state,s,__ATOMIC_RELAXED);\n"
            + "    }\n"
            + "    return s==2u;\n"
            + "}\n"
            + "static bool serializeClientAppUsage(void *target,void *ref,OSSerialize *s) {\n"
            + "    const auto *slot=static_cast<const gaokun::appusage::ClientSlot *>(target);\n"
            + "    if(!slot || !s)return false;\n"
            + "    uint64_t gpuNsVal=0ULL; uint32_t qCntVal=1u; uint64_t lastSubNsVal=0ULL;\n"
            + "    if(!gaokun::appusage::LedgerPool::readSnapshot(slot,uint64_t(uintptr_t(ref)),gpuNsVal,qCntVal,lastSubNsVal)) {\n"
            + "        auto *empty=OSArray::withCapacity(0);\n"
            + "        if(!empty)return false;\n"
            + "        const bool ok=empty->serialize(s);\n"
            + "        empty->release();\n"
            + "        return ok;\n"
            + "    }\n"
            + "    auto *arr=OSArray::withCapacity(1);\n"
            + "    auto *dict=OSDictionary::withCapacity(4);\n"
            + "    if(!arr || !dict){OSSafeReleaseNULL(dict);OSSafeReleaseNULL(arr);return false;}\n"
            + '    auto *api=OSString::withCString("Metal");\n'
            + "    auto *gpuNs=OSNumber::withNumber(gpuNsVal,64);\n"
            + "    auto *lastSubNs=OSNumber::withNumber(lastSubNsVal,64);\n"
            + "    auto *qCnt=OSNumber::withNumber(uint64_t(qCntVal),32);\n"
            + "    bool ok=api && gpuNs && lastSubNs && qCnt &&\n"
            + '            dict->setObject("API",api) &&\n'
            + '            dict->setObject("accumulatedGPUTime",gpuNs) &&\n'
            + '            dict->setObject("lastSubmittedTime",lastSubNs) &&\n'
            + '            dict->setObject("CommandQueueCount",qCnt) &&\n'
            + "            arr->setObject(dict);\n"
            + "    OSSafeReleaseNULL(api);OSSafeReleaseNULL(gpuNs);OSSafeReleaseNULL(lastSubNs);OSSafeReleaseNULL(qCnt);OSSafeReleaseNULL(dict);\n"
            + "    if(ok)ok=arr->serialize(s);\n"
            + "    arr->release();\n"
            + "    return ok;\n"
            + "}\n"
            + "// Audited 26C62 com.apple.iokit.IOGPUFamily::IOGPUDeviceUserClient ABI:\n"
            + "// sizeof(IOUserClient)==216, sizeof(IOGPUDeviceUserClient)==304; C2/D2 only forward\n"
            + "// to IOUserClient::C2/D2 with zero field accesses. AGXDeviceUserClient overrides all\n"
            + "// 7 overridden IOUserClient virtuals (forwarding directly to IOUserClient::) plus all\n"
            + "// 3 appended virtuals so zero IOGPUDeviceUserClient runtime methods are entered.\n"
            + "class IOGPUDeviceUserClient : public IOUserClient {\n"
            + "    OSDeclareAbstractStructors(IOGPUDeviceUserClient)\n"
            + "protected:\n"
            + "    uint8_t _iogpu_reserved[304 - sizeof(IOUserClient)];\n"
            + "public:\n"
            + "    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;\n"
            + "    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;\n"
            + "    void free() APPLE_KEXT_OVERRIDE;\n"
            + "    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,\n"
            + "        IOExternalMethodDispatch *dispatch,OSObject *target,void *reference) APPLE_KEXT_OVERRIDE;\n"
            + "    using IOUserClient::registerNotificationPort;\n"
            + "    IOReturn registerNotificationPort(mach_port_t port,UInt32 type,io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;\n"
            + "    IOReturn clientClose() APPLE_KEXT_OVERRIDE;\n"
            + "    IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP,UInt32 index) APPLE_KEXT_OVERRIDE;\n"
            + "    virtual IOReturn deviceUserClientStart();\n"
            + "    virtual void deviceUserClientStop();\n"
            + "    virtual IOReturn set_display_params_for_gpu(uint64_t,uint64_t);\n"
            + "};\n"
            + "static_assert(sizeof(IOUserClient)==216 && sizeof(IOGPUDeviceUserClient)==304,\n"
            + '              "Qualified original IOGPUDeviceUserClient base extent");\n'
            + 'extern "C" unsigned native_adreno_userclient_base_size(void) {return sizeof(IOGPUDeviceUserClient);}\n'
        ), 1)
        pc_cls = "class AGXDeviceUserClient : public IOUserClient {"
        require(pc.count(pc_cls) == 1, "Publish.cpp AGXDeviceUserClient base changed")
        pc = pc.replace(pc_cls, "class AGXDeviceUserClient : public IOGPUDeviceUserClient {", 1)
        pc_meta = "OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOUserClient)"
        require(pc.count(pc_meta) == 1, "Publish.cpp AGXDeviceUserClient metaclass changed")
        pc = pc.replace(pc_meta, "OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOGPUDeviceUserClient)", 1)
        pc_ext_decl = (
            "    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,\n"
            "        IOExternalMethodDispatch *dispatch,OSObject *target,void *reference) APPLE_KEXT_OVERRIDE;\n"
            "};\n"
            "OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOGPUDeviceUserClient)"
        )
        require(pc.count(pc_ext_decl) == 1, "Publish.cpp externalMethod decl changed")
        pc = pc.replace(pc_ext_decl, (
            "    IOReturn externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,\n"
            "        IOExternalMethodDispatch *dispatch,OSObject *target,void *reference) APPLE_KEXT_OVERRIDE;\n"
            "    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {return IOUserClient::start(provider);}\n"
            "    void stop(IOService *provider) APPLE_KEXT_OVERRIDE {IOUserClient::stop(provider);}\n"
            "    using IOUserClient::registerNotificationPort;\n"
            "    IOReturn registerNotificationPort(mach_port_t port,UInt32 type,io_user_reference_t refCon) APPLE_KEXT_OVERRIDE {\n"
            "        return IOUserClient::registerNotificationPort(port,type,refCon);\n"
            "    }\n"
            "    IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP,UInt32 index) APPLE_KEXT_OVERRIDE {\n"
            "        return IOUserClient::getTargetAndTrapForIndex(targetP,index);\n"
            "    }\n"
            "    IOReturn deviceUserClientStart() APPLE_KEXT_OVERRIDE {return kIOReturnUnsupported;}\n"
            "    void deviceUserClientStop() APPLE_KEXT_OVERRIDE {}\n"
            "    IOReturn set_display_params_for_gpu(uint64_t,uint64_t) APPLE_KEXT_OVERRIDE {return kIOReturnUnsupported;}\n"
            "};\n"
            "OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOGPUDeviceUserClient)"
        ), 1)
        pc_fld = "    bool yieldHint_=false;"
        require(pc.count(pc_fld) == 1, "Publish.cpp yieldHint_ field changed")
        pc = pc.replace(pc_fld, (
            pc_fld + "\n"
            "    task_t ownerTask_=nullptr;\n"
            "    char creator_[gaokun::appusage::kCreatorBytes]{};\n"
            "    gaokun::appusage::ClientSlot *accountingSlot_=nullptr;\n"
            "    uint64_t accountingGen_=0;\n"
            "    void flushCoalitionGpuTime() {\n"
            "        if(accountingSlot_ && gkGpuStatEnabled() && ownerTask_ && current_task()==ownerTask_) {\n"
            "            if(const uint64_t deltaNs=accountingSlot_->ledger.drainPendingCoalitionNs())\n"
            "                ml_gpu_stat_update(deltaNs);\n"
            "        }\n"
            "    }\n"
            "    void releaseAccountingSlot() {\n"
            "        if(accountingSlot_) {\n"
            "            gAppUsagePool.release(accountingSlot_,accountingGen_);\n"
            "            accountingSlot_=nullptr;\n"
            "            accountingGen_=0;\n"
            "        }\n"
            "    }"
        ), 1)
        pc_pub_m = "    void setHandoffOnly() {handoffOnly_=true;}"
        require(pc.count(pc_pub_m) == 1, "Publish.cpp setHandoffOnly changed")
        pc = pc.replace(pc_pub_m, pc_pub_m + "\n    void setOwnerTask(task_t t) {ownerTask_=t;}", 1)
        pc_attach_t = "    if(!provider || !connection->attach(provider)) {"
        require(pc.count(pc_attach_t) == 1, "Publish.cpp attach anchor changed")
        pc = pc.replace(pc_attach_t, "    connection->setOwnerTask(owningTask);\n" + pc_attach_t, 1)

        pc_mount_s = "    proc_selfname(name_,sizeof name_);"
        require(pc.count(pc_mount_s) == 1, "Publish.cpp mount proc_selfname changed")
        pc = pc.replace(pc_mount_s, pc_mount_s + "\n    gaokun::appusage::formatCreator(proc_selfpid(),name_,creator_);", 1)

        pc_devinfo = "        if(g.info)core->attachDeviceInfo(g.info);"
        require(pc.count(pc_devinfo) == 1, "Publish.cpp attachDeviceInfo anchor changed")
        pc = pc.replace(pc_devinfo, (
            pc_devinfo + "\n"
            "        if(!kernel && gkGpuStatEnabled()) {\n"
            "            accountingSlot_=gAppUsagePool.acquire(proc_selfpid(),name_,accountingGen_);\n"
            "            if(accountingSlot_)core->attachAccounting(accountingSlot_,accountingGen_);\n"
            "        }"
        ), 1)

        pc_mount_ret = "    if(core)delete core;\n    return ok;"
        require(pc.count(pc_mount_ret) == 1, "Publish.cpp mount return changed")
        pc = pc.replace(pc_mount_ret, (
            "    if(core)delete core;\n"
            "    if(!ok)releaseAccountingSlot();\n"
            "    if(ok && !kernel) {\n"
            "        if(auto *creator=OSString::withCString(creator_)) {\n"
            '            setProperty("IOUserClientCreator",creator);\n'
            "            creator->release();\n"
            "        }\n"
            "        if(accountingSlot_ && gkGpuStatEnabled()) {\n"
            "            if(auto *ser=OSSerializer::forTarget(accountingSlot_,&serializeClientAppUsage,reinterpret_cast<void *>(uintptr_t(accountingGen_)))) {\n"
            '                setProperty("AppUsage",ser);\n'
            "                ser->release();\n"
            "            }\n"
            "        }\n"
            "    }\n"
            "    return ok;"
        ), 1)

        pc_close_d = "            live_=false;"
        require(pc.count(pc_close_d) == 1, "Publish.cpp clientClose live_=false changed")
        pc = pc.replace(pc_close_d, "            if(g.submit && accountingSlot_)g.submit->detachAccounting(accountingSlot_,accountingGen_);\n            live_=false;", 1)

        pc_close_end = "    if(!status)terminate();\n    return status;"
        require(pc.count(pc_close_end) == 1, "Publish.cpp clientClose return changed")
        pc = pc.replace(pc_close_end, (
            "    flushCoalitionGpuTime();\n"
            '    if(!status){removeProperty("AppUsage");if(accountingSlot_)gAppUsagePool.markClosing(accountingSlot_,accountingGen_);terminate();}\n'
            "    return status;"
        ), 1)

        pc_free = "void AGXDeviceUserClient::free()\n{"
        require(pc.count(pc_free) == 1, "Publish.cpp free() changed")
        pc = pc.replace(pc_free, (
            "void AGXDeviceUserClient::free()\n{\n"
            '    removeProperty("AppUsage");\n'
            "    if(g.lock && g.submit && accountingSlot_){IOLockLock(g.lock);g.submit->detachAccounting(accountingSlot_,accountingGen_);IOLockUnlock(g.lock);}\n"
            "    releaseAccountingSlot();"
        ), 1)

        pc_run = "    return runCore(this,method,input,input_size,output,output_size);"
        require(pc.count(pc_run) == 1, "Publish.cpp run() return changed")
        pc = pc.replace(pc_run, (
            "    const IOReturn st=runCore(this,method,input,input_size,output,output_size);\n"
            "    flushCoalitionGpuTime();\n"
            "    return st;"
        ), 1)

        pub.write_text(pc)
        run("git", "apply", "--no-index", GPU / "ro-cache-skip.patch", cwd=ring)
        run("git", "apply", "--no-index", GPU / "bo-import-unlock.patch", cwd=ring)
        sc = (ring / "NativeAdrenoSubmit.cpp").read_text()
        sc_sub_ts = "    job->submit_ns=submitNs;job->accounting=acct;job->accounting_gen=acctGen;"
        require(sc.count(sc_sub_ts) == 1, "Submit.cpp submit_ns anchor changed")
        sc = sc.replace(sc_sub_ts, sc_sub_ts + "\n    gaokun::appusage::LedgerPool::noteSubmittedIfLive(acct,acctGen,submitNs);", 1)
        (ring / "NativeAdrenoSubmit.cpp").write_text(sc)
    # PR #99: Attach lock-free atomic NativeAdrenoStatus to AGXDeviceUserClient for GET_STATUS
    # and wire real fatal fault producers (Ring/Submit poison, VM fail, primary IRQ fail).
    # desktop_lifecycle adds the sleep/wake producers on the stable build.
    st_h = ring / "NativeAdrenoStatus.h"
    sh = st_h.read_text()
    old_st = (
        "    void noteFault() {if(faults_!=UINT64_MAX)++faults_;}\n"
        "    void noteSuspend() {if(suspends_!=UINT64_MAX)++suspends_;}\n"
        "    uint64_t faults() const {return faults_;}\n"
        "    uint64_t suspends() const {return suspends_;}\n"
        "    NativeAdrenoStatusCounts counts() const {return {faults_,suspends_};}"
    )
    new_st = (
        "    static void bump(uint64_t &v) {\n"
        "        uint64_t cur=__atomic_load_n(&v,__ATOMIC_RELAXED);\n"
        "        while(cur!=UINT64_MAX && !__atomic_compare_exchange_n(&v,&cur,cur+1,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)){}\n"
        "    }\n"
        "    void noteFault() {bump(faults_);}\n"
        "    void noteSuspend() {bump(suspends_);}\n"
        "    uint64_t faults() const {return __atomic_load_n(&faults_,__ATOMIC_ACQUIRE);}\n"
        "    uint64_t suspends() const {return __atomic_load_n(&suspends_,__ATOMIC_ACQUIRE);}\n"
        "    NativeAdrenoStatusCounts counts() const {return {faults(),suspends()};}"
    )
    require(sh.count(old_st) == 1, "NativeAdrenoStatus.h layout changed")
    st_h.write_text(sh.replace(old_st, new_st, 1))

    ps = pub.read_text()
    st_inc = '#include "NativeAdrenoStatus.h"\n'
    st_def = (
        'static NativeAdrenoStatus gGaokunGpuStatus;\n'
        'extern "C" void gaokun_gpu_note_fault(void) { gGaokunGpuStatus.noteFault(); }\n'
    )
    if st_inc not in ps:
        ps = st_inc + ps
    timer_attach = "        if(g.timer)core->attachTimer(g.timer);"
    require(ps.count(timer_attach) == 1, "attachTimer anchor changed")
    ps = ps.replace(
        "bool AGXDeviceUserClient::mount(bool kernel)",
        st_def + "bool AGXDeviceUserClient::mount(bool kernel)",
        1,
    )
    ps = ps.replace(
        timer_attach,
        timer_attach + "\n        core->attachStatus(&gGaokunGpuStatus);",
        1,
    )
    pub.write_text(ps)

    ring_cpp = ring / "NativeAdrenoRing.cpp"
    rc = ring_cpp.read_text()
    old_rp = "IOReturn NativeAdrenoRing::poison()\n{\n    poisoned_=true;return kIOReturnIOError;\n}"
    new_rp = (
        'extern "C" void gaokun_gpu_note_fault(void);\n'
        "IOReturn NativeAdrenoRing::poison()\n{\n"
        "    if(!__atomic_exchange_n(&poisoned_,true,__ATOMIC_ACQ_REL))gaokun_gpu_note_fault();\n"
        "    return kIOReturnIOError;\n}"
    )
    require(rc.count(old_rp) == 1, "NativeAdrenoRing::poison changed")
    ring_cpp.write_text(rc.replace(old_rp, new_rp, 1))

    sub_cpp = ring / "NativeAdrenoSubmit.cpp"
    sc = sub_cpp.read_text()
    old_sp = "IOReturn NativeAdrenoSubmit::poison()\n{\n    poisoned_=true;return kIOReturnIOError;\n}"
    new_sp = (
        'extern "C" void gaokun_gpu_note_fault(void);\n'
        "IOReturn NativeAdrenoSubmit::poison()\n{\n"
        "    if(!poisoned_) {\n"
        "        poisoned_=true;\n"
        "        if(!(ring_ && ring_->poisoned()) && !(vm_ && vm_->poisoned()))gaokun_gpu_note_fault();\n"
        "    }\n"
        "    return kIOReturnIOError;\n}"
    )
    require(sc.count(old_sp) == 1, "NativeAdrenoSubmit::poison changed")
    sub_cpp.write_text(sc.replace(old_sp, new_sp, 1))

    vm_cpp = ring / "NativeAdrenoVm.cpp"
    vc = vm_cpp.read_text()
    vm_sig = "IOReturn NativeAdrenoVm::fail(ArmSmmu4KStatus status)"
    old_vp = "poisoned_=true;result_.operation=status;"
    require(vc.count(vm_sig) == 1 and vc.count(old_vp) == 1, "NativeAdrenoVm::fail changed")
    vc = vc.replace(vm_sig, 'extern "C" void gaokun_gpu_note_fault(void);\n' + vm_sig, 1)
    vc = vc.replace(old_vp, "if(!poisoned_){poisoned_=true;gaokun_gpu_note_fault();}result_.operation=status;", 1)
    vm_cpp.write_text(vc)

    if os.environ.get("GK3_BUILD_KIND") == "stable":
        import desktop_preempt
        desktop_preempt.stage(ring, X / "src/Adreno740")
        import desktop_lifecycle
        desktop_lifecycle.stage(ring)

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
                   "    IOReturn publishMapped(const gkcache::Plan *,bool,gkcache::PinLookup={}) {return publishMapped();}\n"
                   "    IOReturn acquireImported(const uint64_t *h,size_t n,bool,gkcache::PinLookup={},const gkcache::RetireScope & = {}) {return acquireImported(h,n);}\n"
                   "    void markGpuWrite(uint64_t) {}\n"
                   "    void markAllWritableGpuWritten(uint64_t) {}\n"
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
