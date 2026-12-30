"""Check the actual mode gate with a synthetic GIC distributor and PSCI."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class DomainTrial(unittest.TestCase):
    def test_modes_and_retention(self):
        root = Path(__file__).resolve().parents[1]
        patch = (root / 'board/gaokun3/patches/armcpu/nap.patch').read_text()
        added = '\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+'))
        start = added.index('struct GaokunDistImage')
        end = added.index('\n}', added.index('uint64_t gaokunSuspendState', start)) + 2
        code = """
#include <cassert>
#include <cstdint>
unsigned gDist=1, gaokun_domain_check, affinity=254, pending, flags, calls;
int armcpu_psci[4], result[2];
struct {unsigned enabled[31];} gResumeCopy;
unsigned alarmCode=5, enableLine=2, drop;
int gaokun_alarm_action(int mode){assert(!mode); return alarmCode;}
unsigned gaokunSampleAffinity(){return drop && calls?0:affinity;}
unsigned read32(unsigned, unsigned off){
    if(off==0) return 18^((flags&1)<<1);
    if(off==4) return 30;
    if(off==0x140) return enableLine;
    if(off==0x240) return pending;
    assert(off>=0xc08 && off<0xd00);
    return (flags&8) && off==0xc80 ? 8 : 0;
}
unsigned read8(unsigned, unsigned off){
    assert(off>=0x420 && off<0x7e0);
    return 160^((off==0x601)?flags&2:0);
}
uint64_t read64(unsigned, unsigned off){
    assert(off>=0x6100 && off<0x7f00);
    return off==0x7008 ? uint64_t(flags&4)<<32 : 0;
}
unsigned pin, scenario, samples;
void gaokun_tcs_edge(unsigned after){assert(pin && samples==after);++samples;}
int gaokun_pdc_pin(int arm){
    assert(pin!=unsigned(arm));
    if(arm && scenario==1)return 0;
    if(arm && scenario==2)pending=2;
    pin=arm;
    return arm || scenario!=3;
}
void cleanToMemory(void *,unsigned){}
int64_t psciCall(bool hvc,unsigned fn,unsigned mode,unsigned a,unsigned b){
    assert(!hvc && fn==0x8400000f && !a && !b && calls==0 && mode==1);
    return uint32_t(result[calls++]);
}
""" + added[start:end] + """
int main(){
    assert(gaokunDomainPrepare() && calls==0);
    for(unsigned i=0;i<5;i++){
        gaokun_domain_check=1;
        gResumeCopy.enabled[16]=i?2:0;
        affinity=i==1?0:254;
        armcpu_psci[3]=i==2?-1:0;
        gResumeCopy.enabled[1]=gResumeCopy.enabled[2]=gResumeCopy.enabled[3]=i==3?~0u:0;
        flags=i==4?1:0;
        assert(!gaokunDomainPrepare() && calls==0 && gaokun_domain_check==5);
    }
    flags=0;
    for(unsigned i=0;i<2;i++){
        gaokun_domain_check=1; calls=0;
        result[0]=i==0?-3:0; pending=i==1?2:0;
        assert(!gaokunDomainPrepare() && calls==1);
        assert(gaokun_domain_check==(i==0?0xfd06u:8u));
        assert(!gaokunDomainPrepare());
    }
    pending=0;
    for(unsigned change=0;change<16;change++){
        flags=0; calls=0; gaokun_domain_check=1;
        gResumeCopy.enabled[30]=0x80000000;
        assert(gaokunDomainPrepare() && calls==1 && gaokun_domain_check==3);
        flags=change;
        gaokunDomainResume();
        assert(gaokun_domain_check==(0x20004u|((15^change)<<8)));
        assert(!gaokunDomainPrepare());
    }
    for(scenario=0;scenario<4;scenario++){
        flags=pending=calls=0; gaokun_domain_check=2;
        if(scenario==1 || scenario==2){
            assert(!gaokunDomainPrepare() && !pin && gaokun_domain_check==10+scenario);
        } else {
            assert(gaokunDomainPrepare() && pin && gaokun_domain_check==9);
            gaokunDomainResume();
            gaokunDomainResume();
            assert(!pin && gaokun_domain_check==(scenario==3?0x20f24u:0x20f14u));
        }
    }
    for(unsigned fail=0;fail<5;fail++){
        samples=calls=flags=scenario=pending=0; gaokun_domain_check=3;
        alarmCode=fail==1?4:5; enableLine=fail==2?0:2; drop=fail==3;
        if(fail==4)scenario=1;
        assert(gaokunSuspendState()==0x40000004);
        if(fail){
            assert(!gaokunDomainPrepare() && !pin && !samples);
            assert(gaokunSuspendState()==0x40000004);
        } else {
            assert(gaokunDomainPrepare() && pin);
            assert(gaokunSuspendState()==0x4100c344);
            gaokunDomainResume();
            assert(!pin && samples==2 && gaokun_domain_check==0x20f54u);
            assert(gaokunSuspendState()==0x40000004);
        }
    }
    gDistImage.lines[0].id=1023;
    assert(!gDistImage.check());
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'trial'
            subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O2',
                            '-Wall', '-Wextra', '-Werror', '-x', 'c++', '-', '-o', binary],
                           input=code, text=True, check=True)
            subprocess.run([binary], check=True)


if __name__ == '__main__':
    unittest.main()
