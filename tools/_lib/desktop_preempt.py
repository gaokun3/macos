"""A690 dual-ring staging. The pinned A740 driver also supplies the record codec."""


def once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"A690 preempt anchor changed: {old[:80]}")
    return text.replace(old, new)


def stage(ring, original):
    path = ring / "NativeAdrenoRing.cpp"
    src = path.read_text()
    # Restore the pinned software-only secondary attach and postamble setup.
    upstream = (original / path.name).read_text()
    first = "IOReturn NativeAdrenoRing::attachSecondary("
    last = "/* The KMD postamble initializes"
    src = src[:src.index(first)] + upstream[upstream.index(first):upstream.index(last)] + src[src.index(last):]
    src = once(src, "if(preempt_ || secondary_ || stamps_)", "if(stamps_)")
    src = once(src, "RingA6xxPrologueWords+2u+RingA6xxTableWords]",
               "RingA6xxPrologueWords+2u+RingA6xxTableWords+RingPseudoWords+2+RingTableSnapshotWords]")
    # The incoming ring must restore the last executed TTBR, never the next
    # client's queued value. Order the snapshot before the IB1LIST marker.
    anchor = "        if(n)n=packet(words,n,RingWaitMemWrites,nullptr,0);"
    src = once(src, anchor, """        if(n && preempt_) {
            const uint64_t dst=fence_iova_+RingTableSnapshotOffset;
            const uint32_t snapshot[]={(uint32_t)dst,(uint32_t)(dst>>32),
                (uint32_t)table_,(uint32_t)(table_>>32),0};
            n=packet(words,n,RingMemWrite,snapshot,5);
        }
""" + anchor)
    extra = "(preempt_?RingPseudoWords+2u+(table?RingTableSnapshotWords:0u):0u)"
    count = "RingA6xxPrologueWords+(ifpc_?2u:0u)+(table?RingA6xxTableWords:0u)"
    if src.count(count) != 2:
        raise ValueError("A690 prologue size")
    src = src.replace(count, count + "+" + extra)
    anchor = "    if(n!=RingA6xxPrologueWords"
    src = once(src, anchor, """    if(preempt_) {
        const uint32_t regs[]={RingPseudoSmmuInfo,0,0,RingPseudoNonSecureSave,
            (uint32_t)record_iova_,(uint32_t)(record_iova_>>32),RingPseudoNonPrivSave,0,0,
            RingPseudoCounter,0,0};
        const uint64_t post=fence_iova_+RingPostambleOffset;
        const uint32_t amble[]={(uint32_t)post,(uint32_t)(post>>32),RingPostambleWords|(3u<<20)};
        const uint32_t begin=0x0d;
        n=packet(words,n,RingSetPseudoReg,regs,12);
        if(n)n=packet(words,n,RingSetAmble,amble,3);
        if(n)n=packet(words,n,RingSetMarker,&begin,1);
        if(!n)return poison();
    }
""" + anchor)
    src = once(src, "    uint32_t words[RingFenceWords+2u]={0};", """    if(preempt_ && framed) {
        uint32_t marker=0;
        if(AdrenoPM4Type7(RingSetMarker,1,&marker)!=AdrenoPM4Success)return poison();
        ring_[at]=marker;ring_[(at+1)&mask]=0x0e;at=(at+2)&mask;
    }
    uint32_t words[RingFenceWords+2u+RingYieldWords]={0};""")
    anchor = "    for(size_t i=0;i<total;++i)ring_"
    src = once(src, anchor, """    if(preempt_ && framed) {
        const uint32_t yield[]={0,0,1,0};
        total=packet(words,total,RingContextSwitchYield,yield,4);
        if(!total)return poison();
    }
""" + anchor)
    src = once(src, "if(secondary_ || preempt_ || stamps_ || !give_wptr ||", """if(preempt_) {
        extern bool gaokun_select_ring(NativeAdrenoRing *);
        if(!framed || !gaokun_select_ring(this))return poison();
        give_wptr=current_;
    }
    if(stamps_ || !give_wptr ||""")
    src = once(src, "RingFenceWords+((ifpc_ && framed)?2u:0u);",
               "RingFenceWords+((ifpc_ && framed)?2u:0u)+(preempt_?2u+RingYieldWords:0u);")
    path.write_text(src)
    pub = ring / "NativeAdrenoPublish.cpp"
    code = pub.read_text()
    anchor = "static NativeAdrenoStatus gGaokunGpuStatus;"
    code = once(code, anchor, anchor + """
extern bool gaokun_normal_queue(NativeAdrenoSubmit **,NativeAdrenoRing **);""")
    anchor = "    void *procVm_=nullptr;"
    code = once(code, anchor, anchor + """
    NativeAdrenoSubmit *procSubmit_=nullptr;
    NativeAdrenoRing *procRing_=nullptr;""")
    code = once(code, "            opened=core->open(NativeAdrenoAbiVersion,targetVm,g.submit,g.ring,",
                """            procSubmit_=g.submit;procRing_=g.ring;
            gaokun_normal_queue(&procSubmit_,&procRing_);
            opened=core->open(NativeAdrenoAbiVersion,targetVm,procSubmit_,procRing_,""")
    code = once(code, "!g.submit || g.submit->forgetVm(procVmObj_", "!procSubmit_ || procSubmit_->forgetVm(procVmObj_")
    code = once(code, "if(!g.ring->fenceValue(&value))",
                "if(!(connection->procRing_?connection->procRing_:g.ring)->fenceValue(&value))")
    code = once(code, "connection->perProc_ && g.ring && g.submit && g.clock.now_us",
                "connection->perProc_ && connection->procRing_==g.ring && g.ring && g.submit && g.clock.now_us")
    code = code.replace("g.submit->detachAccounting(accountingSlot_,accountingGen_)",
                        "(procSubmit_?procSubmit_:g.submit)->detachAccounting(accountingSlot_,accountingGen_)")
    pub.write_text(code)
