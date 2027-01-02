// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the staged board GMU loader through the first wake request.
// Stop there deliberately. No simulated handshake can count as live success.
#include "A690Gmu.h"
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

static _Alignas(16384) uint32_t heap[0x1010000/4];
static uint8_t firmware[0x100000];
static uint32_t reset,stop,ready,starts,sequencer,busy,acked,stuck,busyReads;
static int rd(void *c,unsigned w,size_t off,uint32_t *v) {
    (void)c;
    *v=0;
    if(w==A690GmuRscc && off==0x101*4){
        if(starts){assert(acked);busyReads++;}
        *v=busy;
    }
    if(w==A690GmuCore && off==0x9308*4 && starts){*v=2;acked=1;}
    if(w==A690GmuCore && off==0x5000*4)*v=reset;
    if(w==A690GmuCore && off==0x5180*4)*v=ready;
    if(w==A690GmuRscc && off==0x004*4)*v=stop;
    return 0;
}
static int wr(void *c,unsigned w,size_t off,uint32_t v) {
    (void)c;
    if(w!=A690GmuCore)++sequencer;
    if(w==A690GmuCore && off==0x9307*4) {
        if(v==2){++starts;return stuck?0:-1;}
        if(v==1)stop=1u<<16;
    }
    return 0;
}
static int barrier(void *c){(void)c;return 0;}
static int clock_us(void *c,uint64_t *v){(void)c;*v=1;return 0;}
static int delay(void *c,unsigned n){(void)c;(void)n;return 0;}
int main(int argc,char **argv){
    assert(argc==2);
    FILE *fp=fopen(argv[1],"rb");
    assert(fp);
    size_t bytes=fread(firmware,1,sizeof firmware,fp);
    assert(bytes && feof(fp));fclose(fp);
    A690GmuConfig config={A690_GMU_CHIP_ID,firmware,bytes,
        {heap,0xffc000,0x4000},{heap+0xffc000/4,0x4000,0x60000000},
        {heap+0x1000000/4,0x4000,0x60004000},{heap+0x1004000/4,0x4000,0x60008000},32};
    for(unsigned flags=0;flags<32;flags++){
        A690GmuDevice d={0};
        d.io=(A690GmuIo){NULL,{A690_GMU_CORE_BYTES,A690_GMU_RSCC_BYTES,A690_GMU_PDC_BYTES},rd,wr,barrier};
        d.services=(A690GmuServices){NULL,clock_us,delay};
        d.rscc_stopped=flags&1;
        reset=(flags>>1)&1;ready=(flags>>2)&1;stop=(flags&8)?1u<<16:0;
        starts=sequencer=busyReads=acked=0;
        busy=flags>>4; stuck=busy && d.rscc_stopped;
        const int wake=reset && (d.rscc_stopped?stop!=0:!ready && !busy);
        A690GmuResult r={0};
        assert(A690GmuLoadAndStartHfi(&d,&config,&r)!=A690GmuSuccess);
        assert(!r.hfi_ready_observed && !r.firmware_ready_observed);
        assert(starts==(unsigned)wake);
        assert((sequencer!=0)==(wake && !d.rscc_stopped));
        if(!wake)assert(!r.write_attempts);
        if(wake && stuck)assert(acked && busyReads && r.phase==3 && !r.memory_changed);
    }
    puts("PASS 32 cold / stopped RSC combinations, stale HFI, reset guard, single wake, post-ACK busy timeout");
}
