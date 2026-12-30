"""Model the one-shot power request without invoking firmware."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class CoreTrial(unittest.TestCase):
    def test_collapse(self):
        patch = Path(__file__).resolve().parents[1] / "board/gaokun3/patches/armcpu/nap.patch"
        added = "\n".join(l[1:] for l in patch.read_text().splitlines() if l.startswith("+"))
        start = added.index("struct GaokunCoreGate")
        end = added.index("\n}", added.index("void gaokunTryCore", start)) + 2
        code = """
#include <cstdint>
#include <cassert>
#include <initializer_list>
using vm_offset_t = uintptr_t;
constexpr unsigned gaokunArmed=0x1f1000;
unsigned gaokun_core_trial, gaokun_vector_check=0x03ff03ff, gaokun_resume_check=gaokunArmed;
unsigned gSleepHvc=0,gDist=1,gCounterHz=19200000,gSleepWakeAfterS=120,armcpu_smp_conduit=1;
unsigned armcpu_psci[4]={2,0x10001,3,0},gaokun_nap_masks[8]={0,0,0,0,0,0,0xfe,0};
unsigned alarm=5,extra,pending,ctrl,enabled=2,lines=30,calls,clean;
struct {unsigned phase=3,entries=0,cpu_off_failures=0;} armcpu_sleep_stats;
struct {
    unsigned words=31,sequence=0,sequenceCheck=UINT32_MAX;
    uint64_t start=100,deadline=100+120ull*19200000;
    bool ready(unsigned w){return words==w;}
} gResumeCopy;
char LowResetVectorBase[4];
uint64_t entry=0x130000000ULL,now=120;
uint64_t counter(){return now;}
uint64_t ml_static_vtop(vm_offset_t v){assert(v==(uintptr_t)LowResetVectorBase);return entry;}
unsigned gaokun_alarm_action(int mode){assert(!mode);return alarm;}
unsigned read32(unsigned base,unsigned off){
    assert(base==gDist);
    if(off==0)return ctrl;
    if(off==4)return lines;
    if(off==0x240)return pending;
    if(off==0x140)return enabled;
    assert(off>=0x104 && off<=0x178);
    return off==0x178?extra:0;
}
void cleanToMemory(void *p,unsigned len){
    if(clean==0)assert(p==gaokun_nap_masks && len==32 && gaokun_core_trial==2);
    else assert(clean==1 && p==&gaokun_core_trial && len==4 && gaokun_core_trial==3);
    ++clean;
}
uint64_t gaokunSuspendState(){return 0x40000004ULL;}
bool gaokunDomainPrepare(){return true;}
void gaokunDomainResume(){}
int result;
int64_t psciCall(bool hvc,uint64_t id,uint64_t state,uint64_t pc,uint64_t context){
    assert(!hvc && id==0xc4000001 && state==0x40000004 && pc==entry && !context);
    assert(gaokun_core_trial==3 && clean==2 && calls++==0);
    if(result==1)throw 1;
    return result;
}
""" + added[start:end] + """
int main(){
    gaokunTryCore();
    assert(!gaokun_core_trial && !calls);
    for(auto p:{&gSleepHvc,&gDist,&gCounterHz,&gSleepWakeAfterS,&armcpu_smp_conduit,
                armcpu_psci,armcpu_psci+1,armcpu_psci+2,&gaokun_vector_check,
                &gaokun_resume_check,&alarm,&extra,&enabled,&gaokun_nap_masks[6],
                &armcpu_sleep_stats.phase,&armcpu_sleep_stats.entries,
                &armcpu_sleep_stats.cpu_off_failures,&gResumeCopy.words,&gResumeCopy.sequence,
                &gResumeCopy.sequenceCheck,&lines}){
        gaokun_core_trial=1;
        *p^=1;
        gaokunTryCore();
        *p^=1;
        gaokunTryCore();
        assert(gaokun_core_trial>=0x201 && !calls && !clean);
    }
    for(unsigned i=0;i<6;++i){
        gaokun_core_trial=1;
        if(i==0)pending=2;
        if(i==1)ctrl=0x80000000;
        if(i==2)now=19200100;
        if(i==3)now=99;
        if(i==4)entry++;
        if(i==5)gResumeCopy.deadline--;
        gaokunTryCore();
        assert(gaokun_core_trial>=0x201 && !calls && !clean);
        pending=ctrl=0;now=120;entry=0x130000000ULL;
        gResumeCopy.deadline=100+120ull*19200000;
    }
    for(int rc:{0,-1,-2,-3,-6,-9,1}){
        calls=clean=0;
        result=rc;
        gaokun_core_trial=1;
        try {gaokunTryCore();} catch(int x){assert(rc==1 && x==1);}
        assert(gaokun_core_trial==(rc==1?3u:0x100u|(rc&255u)));
        gaokunTryCore();
        assert(calls==1 && clean==2);
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / "core"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2",
                            "-Wall", "-Wextra", "-Werror", "-x", "c++", "-",
                            "-o", output], input=code, text=True, check=True)
            subprocess.run([output], check=True)


if __name__ == "__main__":
    unittest.main()
