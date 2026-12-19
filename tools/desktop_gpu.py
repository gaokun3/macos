"""Gaokun3 physical GPU objects. Adapt the pinned pipa sources only in the build tree."""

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
    pins = json.loads((R / "sources.json").read_text())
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
        s = 'extern "C" unsigned gk_display_submit;\n' + s.replace(
            issue,
            issue
            + "\n    if(!status)__atomic_store_n(&gk_display_submit,value,__ATOMIC_RELEASE);",
        )
    submit.write_text(s.replace("native_adreno_unstick[13]=timeout_us;", ""))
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
extern "C" uint32_t gaokun_flush_epoch(void);
extern "C" bool gaokun_await_flush(uint32_t,uint64_t);
#if GK3_MAIN
extern "C" void gaokun_wallpaper_denied(const char *);
#endif
static uint32_t gkPluginStep;
static bool desktopTask() {
    char name[20]={};
    proc_selfname(name,sizeof name);
    const char *identity=csproc_get_identity(current_proc());
    return !strcmp(name,"WindowServer") && csproc_get_platform_binary(current_proc()) &&
        identity && !strcmp(identity,"com.apple.WindowServer");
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
    if(!desktopTask()) {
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
    if(!desktopTask() || type==NativeAdrenoScanoutType || type==NativeAdrenoMailboxType)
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
        """    if(!desktopTask())return kIOReturnNotPermitted;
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
    pub.write_text(s + '\n#include "GaokunStats.inc"\n')
    if os.environ.get("GK3_BUILD_KIND") == "stable":
        # Reuse the installed Turnip legacy manifest format. This patch
        # applies to the staged A690 driver only, after the A2a hooks.
        run("git", "apply", "--no-index", GPU / "cache-scope.patch", cwd=ring)
        run("git", "apply", "--no-index", GPU / "preflight.patch", cwd=ring)
    return [ring / f"NativeAdreno{name}.cpp" for name in names]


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
    sp.run(
        [sys.executable, tree / "scripts/build-adreno740-accelerator.py"],
        env=env,
        cwd=tree,
        check=True,
    )
    return tree / "build/adreno740-accelerator/NativeAdrenoAccelerator.late.o"
