#include "GaokunScale.h"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace gkpanel;
int main(){
    uint32_t src[4]={0,0,1600,1200},dst[4]={0,0,800,600};
    assert(ratio(src,dst,800,600)==2 && ratio(dst,dst,800,600)==1);
    for(unsigned i=0;i<4;i++){++src[i]; assert(!ratio(src,dst,800,600)); --src[i];}
    for(unsigned i=0;i<4;i++){++dst[i]; assert(!ratio(src,dst,800,600)); --dst[i];}
    assert(!ratio(src,dst,0,0));
    constexpr unsigned w=800,h=600,sp=2*w+6,dp=w+3;
    std::vector<uint32_t> in(sp*2*h,0xdeadbeef),out(dp*h,0xbeef);
    for(unsigned y=0;y<2*h;y++)for(unsigned x=0;x<w*2;x++)in[y*sp+x]=x%2?0x00ff00:0xff00ff;
    uint64_t lit=0;
    auto copy=[&](uint64_t d,uint64_t s,uint64_t stride){
        return reduce<uint32_t>(out.data(),d,dp*4,in.data(),s,stride,w,h,nullptr,lit);
    };
    assert(!copy(out.size()*4-1,in.size()*4,sp*4));
    assert(!copy(out.size()*4,in.size()*4-1,sp*4));
    assert(!copy(out.size()*4,in.size()*4,w*8-4));
    assert(!copy(out.size()*4,in.size()*4,UINT64_MAX));
    assert(!reduce<uint32_t>(in.data(),dp*h*4,dp*4,in.data(),in.size()*4,sp*4,w,h,nullptr,lit));
    assert(out[0]==0xbeef && copy(out.size()*4,in.size()*4,sp*4));
    assert(lit==w*h);
    for(unsigned y=0;y<h;y++)for(unsigned x=0;x<dp;x++)assert(out[y*dp+x]==(x<w?0xff808080:0xbeef));
    uint8_t lut[32768]={};lut[0x3c00]=255;
    uint64_t half[4]={0x3c00,0x3c00,0x3c00,0x3c00};
    assert(!reduce<uint64_t>(out.data(),4,4,half,32,16,1,1,nullptr,lit));
    assert(reduce<uint64_t>(out.data(),4,4,half,32,16,1,1,lut,lit));
    assert(out[0]==0xffff0000 && lit==1);
    puts("PASS 480000 pixels, padding, RGhA, geometry, aliasing and short buffers");
}
