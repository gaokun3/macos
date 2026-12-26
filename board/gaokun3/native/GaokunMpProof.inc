// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included inside GaokunMpCheck.cpp's private namespace. IHI 0062D.c
// tables 2-9, 2-11 and sections 17.3.8/9. Linux arm-smmu.h and
// io-pgtable-arm.c define the matching register offsets and S2 rights.
// Only the CB6 -> CB126 path to our one WC allocation may be examined.
// No new physical mapping, arbitrary IOVA input, reverse search or dump.
class MpPageProof {
    static constexpr uint64_t limit=1ull<<36;
    static constexpr unsigned tcrOff=0x30,rootOff=0x20;
    // At most L1 + L2 + four L3 entries. A block or 64K leaf is read
    // once per pass. Never inspect the other entries of a table.
    struct Entry {uint64_t address,value;};
    Entry observed[6]{};
    uint64_t root=0,physical=0;
    unsigned control=0,entries=0,passes=0,granule=0,level=0,covered=0;
    static bool path(const Route &r) {
        return r.matches==1 && r.slot==8 && r.cb==6 && r.kind==translate &&
            DomainView::exactSid(r.smr,mp.sid) && r.s2cr==6 &&
            r.id0==0x7c017ed4u && r.id1==0x6000007fu && r.id2==0x5111 &&
            (r.control==0x210406 || r.control==0x2e0406) && r.cbarOff==0x1018 && r.secondOff==0x11f8 &&
            nestedPair(r.cbar,r.secondAttr) && nextContext(r.cbar)==126 &&
            (r.firstFormat&1) && (r.secondFormat&1) && !(r.sctlr&1) &&
            (r.secondCtl&0x11)==1 && r.bank.mapping && r.second.mapping &&
            (r.second.mapping->getMapOptions()&kIOMapReadOnly) &&
            r.global.read(0)==r.control && !r.global.read(0x48) &&
            r.global.read(0x800+4*r.slot)==r.smr && r.global.read(0xc00+4*r.slot)==r.s2cr &&
            r.global.read(r.cbarOff)==r.cbar && r.global.read(r.secondOff)==r.secondAttr &&
            r.global.read(r.cbarOff+0x800)==r.firstFormat &&
            r.global.read(r.secondOff+0x800)==r.secondFormat &&
            r.bank.read(0)==r.sctlr && r.second.read(0)==r.secondCtl &&
            !((r.bank.read(0x58)|r.second.read(0x58))&cbFaultBits);
    }
    static uint64_t tableRoot(const Window &w) {
        // One aligned register read, never a torn low/high pair.
        if(!w.ptr || w.length<rootOff+8 || (uintptr_t(w.ptr)&7))return 0;
        const uint64_t v=*reinterpret_cast<const volatile uint64_t *>(w.ptr+rootOff/4);
        __asm__ volatile("dsb ld":::"memory");
        return v;
    }
    bool stable(const Route &r) const {
        return path(r) && r.second.read(tcrOff)==control && tableRoot(r.second)==root;
    }
    static bool normal(uint64_t pa) {
        // phystokv_range can panic outside the physical aperture. Check
        // both bounds, the native 16K page and EFI exclusions first.
        if((pa&7) || pa>=limit || pa<vm_first_phys || pa>=vm_last_phys ||
           pa<gPhysBase || real_phys_size<8 || pa-gPhysBase>real_phys_size-8 ||
           (pa>=arm_vm_kernelcache_phys_start && pa<arm_vm_kernelcache_phys_end))return false;
        const auto pn=ppnum_t(atop(pa));
        return pmap_valid_page(pn) && (pmap_cache_attributes(pn)&VM_WIMG_MASK)==VM_WIMG_DEFAULT;
    }
    int descriptor(const Route &r,uint64_t pa,unsigned n,uint64_t &out) {
        if(n>=6 || (pa&~uint64_t(page-1))==physical || !stable(r))return -264;
        if(passes && (n>=entries || observed[n].address!=pa))return -265;
        if(!normal(pa))return -266;
        vm_size_t span=8;
        const auto va=phystokv_range(pa,&span);
        if(!va || (va&7) || span!=8 || !ml_validate_nofault(va,8) ||
           kvtophys(va)!=pa)return -267;
        __asm__ volatile("dsb sy":::"memory");
        if(ml_nofault_copy(va,reinterpret_cast<vm_offset_t>(&out),8)!=8 ||
           !normal(pa) || kvtophys(va)!=pa || !stable(r))return -267;
        if(passes && observed[n].value!=out)return -265;
        if(!passes)observed[n]={pa,out};
        return 0;
    }
    int inspect(const Route &r) {
        // 36-bit output, no hardware AF/dirty updates, non-reserved SH.
        // Linux writes bit 31 (RES1), older AArch64 firmware may read 0.
        const unsigned size=control&63,sl=(control>>6)&3,tg=(control>>14)&3;
        if((control&0x7fff0000u)!=0x10000u || ((control>>12)&3)==1 ||
           size<28 || size>32 || sl!=1 || tg>1 || root>=limit || !root)return -262;
        if((physical+page-1)>>(64-size))return -263;
        granule=tg?16:12;
        const unsigned first=tg?2:1,step=granule-3;
        const unsigned rootBits=64-size-(granule+step*(3-first));
        if(root&((1ull<<(rootBits+3))-1))return -262;
        if(!passes) {
            gaokun_usb_log("MPFMT bits=%u shift=%u first=%u",64-size,granule,first);
            gaokun_usb_checkpoint();
        }
        const auto pageMask=(1ull<<granule)-1;
        uint64_t table=root;
        uint64_t ancestors[3]{};
        unsigned n=0;
        covered=0;
        for(level=first;level<=3;++level) {
            for(unsigned i=0;i<level-first;++i)
                if((ancestors[i]&~pageMask)==(table&~pageMask))return -268;
            ancestors[level-first]=table;
            const unsigned shift=granule+step*(3-level);
            const unsigned bits=level==first?rootBits:step;
            const auto slot=(physical>>shift)&((1ull<<bits)-1);
            const uint64_t at=table+slot*8;
            uint64_t d=0;
            if(int err=descriptor(r,at,n++,d))return err;
            if(level<3 && (d&3)==3) {
                if((d&(~(limit-1)|pageMask))!=3)return -268;
                table=d&~pageMask;
                if(!table)return -268;
                continue;
            }
            const uint64_t offset=(1ull<<shift)-1;
            for(unsigned i=0;i<4;++i) {
                if(i && shift==12) {
                    if(int err=descriptor(r,at+i*8,n++,d))return err;
                }
                // Reject malformed/contiguous/DBM descriptors and unknown
                // attribute overrides. Do not follow a non-identity leaf.
                const uint64_t mask=(limit-1)&~offset;
                constexpr uint64_t other=0xfffull|(3ull<<53)|(15ull<<55);
                if((d&3)!=(level==3?3u:1u) || (d&~(mask|other)))return -269;
                const unsigned attr=(d>>2)&15,access=(d>>6)&3;
                if(!(d&(1u<<10)) || ((d>>8)&3)==1 || (attr!=5 && attr!=15))return -270;
                if(!(access&1) || (i && !(access&2)))return -271;
                const uint64_t target=physical+i*4096;
                if(((d&mask)|(target&offset))!=target)return -272;
                ++covered;
            }
            if(passes && n!=entries)return -265;
            entries=n;
            return 0;
        }
        return -268;
    }
public:
    int verify(const Route &r,const ProbePage &arena) {
        if(!arena.owned() || !path(r))return -260;
        if(!passes) {
            physical=arena.physical;
            control=r.second.read(tcrOff);
            root=tableRoot(r.second);
        }
        if(physical!=arena.physical || !stable(r))return -261;
        const int rc=inspect(r);
        if(rc)return rc;
        if(covered!=4 || !stable(r) || !arena.owned())return -265;
        ++passes;
        return 0;
    }
    void report(int rc)const {
        gaokun_usb_log("MPPAGE rc=%d passes=%u sub=%u entries=%u shift=%u level=%u",
            rc,passes,covered,entries,granule,level);
    }
};
