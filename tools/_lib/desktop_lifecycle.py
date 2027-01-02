"""Stable desktop reset and sleep hooks in the pinned A650 publisher."""


def stage(ring):
    def change(unit, old, new):
        path = ring / ("NativeAdreno" + unit)
        src = path.read_text()
        if src.count(old) != 1:
            raise ValueError(f"lifecycle anchor changed in {unit}: {old[:60]}")
        path.write_text(src.replace(old, new))

    # Reset loss is distinct from an uncertain SMMU update. Leave unmap,
    # releaseAll and ASID teardown available to the owner of a reset VM.
    anchor = "    bool poisoned() const {return poisoned_;}"
    change("Vm.h", anchor, anchor + """
    bool resetLost() const {return resetLost_;}
    void markResetLost() {resetLost_=true;}
private:
    bool resetLost_=false;
public:""")
    change("Vm.cpp", "poisoned_=true;gaokun_gpu_note_fault();", """poisoned_=true;
        extern bool gaokun_gpu_recovery();
        if(!fault_streams_ && gaokun_gpu_recovery())markResetLost();
        else gaokun_gpu_note_fault();
    """)
    change("UserClient.cpp", "    Tally tally(method,&tally_result,clock);", """    Tally tally(method,&tally_result,clock);
    extern bool gaokun_gpu_blocked();
    if(method!=NativeAdrenoMethodGetStatus) {
        if(gaokun_gpu_blocked())return kIOReturnNotReady;
        if(vm_ && vm_->resetLost() && (method==NativeAdrenoMethodWaitFence ||
           method==NativeAdrenoMethodSubmit || method==gkcache::method || method==gkcache::flexMethod))
            return kIOReturnIOError;
    }""")
    change("UserClient.cpp", "reply->faults=counts.faults;", """reply->faults=counts.faults;
    if(vm_ && vm_->resetLost() && reply->faults!=UINT64_MAX)++reply->faults;
    """)
    change("Submit.h", "    NativeAdrenoSubmit()=default;", """    NativeAdrenoSubmit()=default;
    // Called only under the publish lock. Never attribute a shared VM,
    // an ambiguous queue or a mixture of active VMs to an individual.
    NativeAdrenoVm *resetOwner() const {
        NativeAdrenoVm *owner=nullptr;
        for(const auto &j:jobs_)if(j.active) {
            if(!j.vm || j.vm==vm_ || (owner && owner!=j.vm))return nullptr;
            owner=j.vm;
        }
        return owner;
    }
    bool afterRestart(NativeAdrenoVm *lost) {
        if(outstanding() && (!lost || resetOwner()!=lost))return false;
        table_vm_=vm_;
        if(lost)lost->markResetLost();
        for(auto &j:jobs_)if(j.active) {
            ++stats_.poisoned_jobs;
            if(release(j))return false;
        }
        poisoned_=false;
        return true;
    }""")
    # Drain at a VM boundary only in the opt-in recovery profile. Keep every
    # reference pinned on an uncertain commit, just as in the original code.
    change("Submit.cpp", "    IOReturn swept=retireCompleted();", """    extern bool gaokun_gpu_recovery();
    if(gaokun_gpu_recovery()) {
        if(avm->resetLost())return kIOReturnIOError;
        for(const auto &j:jobs_)if(j.active && j.vm!=avm) {
            IOReturn drain=waitAll(clock,200000);
            if(drain)return drain;
            break;
        }
    }
    IOReturn swept=retireCompleted();""")

    change("Status.h", "    void noteSuspend() {bump(suspends_);}", """    void noteSuspend() {bump(suspends_);}
    void noteResume() {bump(resumes_);}
    uint64_t resumes() const {return __atomic_load_n(&resumes_,__ATOMIC_ACQUIRE);}
private:
    uint64_t resumes_=0;
public:""")
    anchor = "static NativeAdrenoStatus gGaokunGpuStatus;"
    change("Publish.cpp", anchor, anchor + """
extern bool gaokun_gpu_blocked();
extern bool gaokun_reset_probe(NativeAdrenoVm *,const char *);
extern bool gaokun_defer_fault();
extern "C" void gaokun_global_fault();
extern "C" void gaokun_global_fault() {gGaokunGpuStatus.noteFault();}
extern "C" void gaokun_gpu_power_note(bool);
extern "C" void gaokun_gpu_power_note(bool wake) {
    if(wake)gGaokunGpuStatus.noteResume();
    else gGaokunGpuStatus.noteSuspend();
}""")
    # GET_STATUS.faults is treated as permanent device loss by NativeMetal.
    # A recoverable IRQ must not broadcast that signal to every client.
    change("Publish.cpp", "gaokun_gpu_note_fault(void) { gGaokunGpuStatus.noteFault(); }",
           "gaokun_gpu_note_fault(void) { if(!gaokun_defer_fault())gaokun_global_fault(); }")
    anchor = "           method==gkcache::method || method==gkcache::flexMethod) {\n"
    change("Publish.cpp", anchor + "            if(!connection->live_ || connection->draining_) {",
           anchor + """            if(connection->live_ && !connection->draining_ && connection->perProc_ &&
               gaokun_reset_probe(connection->procVmObj_,connection->name_)) {
                status=kIOReturnIOError;
                handled=true;
            } else if(!connection->live_ || connection->draining_) {""")
    change("Publish.cpp", "        if(!handled)status=connection->live_?",
           """        if(!handled && method!=NativeAdrenoMethodGetStatus && gaokun_gpu_blocked()) {
            status=kIOReturnNotReady;
            handled=true;
        }
        if(!handled)status=connection->live_?""")
