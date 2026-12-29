// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-sheng b33607ab68f2, package/WifiNet.cpp,
// WifiLink.h and ShengEthernet.cpp. Copyright (c) 2026 UniXNU contributors.
// See ../LICENSE-sheng. WifiScan*.h come from the pinned build recipe.
// One physical station. Only the owner feeds the cache. No radio operations,
// password intake, or firmware calls from either Apple80211 request path.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/errno.h>
#include "WifiScan.h"
#include "WifiScanPolicy.h"
#include "WifiScanResult.h"

namespace gkwlan {
constexpr uint32_t setCode=0x802869c8U, getCode=0xc02869c9U;
struct Request {
    char name[16];
    int32_t type,value;
    uint32_t len,padding;
    uint64_t data;
};
static_assert(sizeof(Request)==40 && __builtin_offsetof(Request,data)==32);
using Result=sheng_wifi_scan_result;
using Channel=sheng_wifi_channel;
static_assert(sizeof(Result)==0x8e8 && __builtin_offsetof(Result,timestamp)==0x8d0 &&
              __builtin_offsetof(Result,elements)==0x8c);
struct Channels { uint32_t version,count; Channel list[401]; uint32_t unused; };
static_assert(sizeof(Channels)==4824);
union Reply { Result scan; Channels bands; uint32_t word[16]; uint8_t bytes[256]; };
enum Type {
    Ssid=1, Auth=2, CipherKey=3, Chan=4, PowerSave=5, TxPower=7, Rate=8, Bssid=9,
    Scan=10, Next=11, Caps=12, State=13, Phy=14, Op=15, Rssi=16, Noise=17,
    Power=19, Assoc=20, AssocResult=21, Disconnect=22, Supported=27, Locale=28,
    Deauth=29, Driver=43, Hardware=44, CountryCode=51, Multi=86,
    ScanCacheClear=90, Current=103, ChannelInfo=207, HwSupported=254,
    AbortScan=382, DhcpAllow=552, Connection=563
};
// Matches Ath12kWifi@61c3fac src/nw_sta.c negotiated capabilities (11a/b/g/n/ac; no HE yet).
constexpr uint32_t kPhySupported=0x1U|0x2U|0x4U|0x8U|0x10U|0x80U;
constexpr unsigned dataMax=0x3c00, dataAt=8, requestAt=dataAt+dataMax, inputSize=requestAt+sizeof(Request);
static_assert(inputSize==0x3c30);
// Like the sheng type-0 client, ignore all user pointers and reserved bits.
// The method receives either an explicit buffer length or the output capacity.
inline int decode(const uint8_t *p,size_t size,size_t room,Request &r,bool &set) {
    if(!p || size!=inputSize)return EINVAL;
    uint32_t op,sent;
    memcpy(&op,p,4);memcpy(&sent,p+4,4);
    memcpy(&r,p+requestAt,sizeof(r));
    r.data=0;r.padding=0;
    if((op!=getCode && op!=setCode) || sent>dataMax || r.len>dataMax)return EINVAL;
    set=op==setCode;
    if(!r.len) {
        if(set)r.len=sent;
        else if(sent)r.len=uint32_t(sent<room?sent:room);
        else if(room>4)r.len=uint32_t(room<dataMax?room:dataMax);
    }
    return 0;
}
constexpr uint32_t frequencies[]={2412,2417,2422,2427,2432,2437,2442,2447,2452,2457,2462,5180,5200,5220,5240,5745,5765,5785,5805,5825};
inline Channel channel(unsigned mhz) {
    // sheng WifiLink.h, restricted to 20 MHz and the audited passive list.
    for(auto f:frequencies)if(f==mhz)
        return {1U,(f-(f>=5000?5000U:2407U))/5U,2U|(f>=5000?0x10U:8U)};
    return {};
}
// Tracks the last valid kPower SET received while WCN6855 firmware is still
// booting so a boot-time power-off request is never silently dropped before
// sheng_wifi_net_start installs the live handler.
// pending: 0 = none, 1 = power off requested, 2 = power on requested.
struct PreReadyPower {
    uint32_t pending=0U;
    int record(const uint8_t *in,unsigned inLen) {
        if(!in || inLen<12U)return EINVAL;
        uint32_t w[3]{};
        memcpy(w,in,sizeof(w));
        __atomic_store_n(&pending,w[2]?2U:1U,__ATOMIC_RELEASE);
        return 0;
    }
    int consume() {
        const uint32_t v=__atomic_exchange_n(&pending,0U,__ATOMIC_ACQ_REL);
        return v==0U?-1:(v==2U?1:0);
    }
};
// Answer airportd's early bind/probe requests cleanly while WCN6855 firmware is
// still booting (before sheng_ethernet_wifi_attach installs the live handler).
// Keeps the radio reported as powered off until the live stack attaches, while
// validating and retaining any pre-ready Power SET for handover before auto-join.
inline int preReadyRequest(Request &q,bool set,const uint8_t *in,unsigned inLen,
                           Reply &out,unsigned &size,PreReadyPower *pwr=nullptr) {
    size=0;
    if(q.len>dataMax)return EINVAL;
    if(set) {
        switch(q.type) {
        case Scan:case Multi:case Assoc:return ENETDOWN;
        case Power:
            if(!in || inLen<12U)return EINVAL;
            return pwr?pwr->record(in,inLen):0;
        case PowerSave:case Locale:case CountryCode:
        case ScanCacheClear:case AbortScan:case Disconnect:case Deauth:
        case Auth:case CipherKey:return 0;
        default:return EOPNOTSUPP;
        }
    }
    memset(&out,0,sizeof(out));
    auto *w=out.word;
    auto emit=[&](unsigned len){size=q.len<len?q.len:len;return size?0:EINVAL;};
    auto value=[&](unsigned x){
        if(!q.len){q.value=int32_t(x);return 0;}
        w[0]=1;w[1]=x;return emit(8);
    };
    auto raw=[&](const void *src,unsigned n){
        if(n>sizeof(out.bytes))return EINVAL;
        memcpy(out.bytes,src,n);int rc=emit(n);q.len=n;return rc;
    };
    switch(q.type) {
    case Power:w[0]=1;w[1]=1;w[2]=0;return emit(24);
    case State:return value(0);
    case Op:return value(1);
    case Auth:w[0]=1;w[1]=1;w[2]=0;return emit(16);
    case PowerSave:return value(0);
    case TxPower:return value(15);
    case Rate:return value(0);
    case Caps:
        sheng_wifi_caps_fill(out.bytes);
        {int rc=emit(SHENG_WIFI_CAPS_BYTES);q.len=SHENG_WIFI_CAPS_BYTES;return rc;}
    case Phy:w[0]=1;w[1]=kPhySupported;w[2]=0;return emit(12);
    case Driver:case Hardware:{
        const char *name=q.type==Driver?"nativewifi 1":"WCN6855";
        memcpy(out.bytes,name,strlen(name));return emit(256);}
    case CountryCode:return raw("00",3);
    case Noise:
        w[0]=1;w[1]=1;w[2]=0;
        for(unsigned i=3;i<13;++i)w[i]=uint32_t(int32_t(-95));
        return emit(52);
    case AssocResult:return value(0);
    case Supported:case HwSupported:
        out.bands.version=1;
        for(auto f:frequencies){
            Channel ch=channel(f);
            ch.flags|=0x80U;
            out.bands.list[out.bands.count++]=ch;
        }
        return emit(sizeof(Channels));
    case ChannelInfo:w[0]=1;return emit(16);
    case Connection:case DhcpAllow:
        if(!q.len)return value(0);
        w[0]=0;return emit(4);
    case Ssid:case Bssid:case Chan:case Rssi:case Current:return ENOENT;
    case Next:return EIO;
    default:return EOPNOTSUPP;
    }
}
struct Record {
    Result result;
    uint64_t when;
};
struct Cache {
    Record entries[32]{};
    unsigned count=0,cursor=0,current=32;
    bool up=false,scanned=false,failed=false;
    bool heard(const uint8_t *mac,const char *ssid,unsigned n,unsigned mhz,int dbm,
               unsigned interval,unsigned caps,const uint8_t *ie,unsigned bytes,uint64_t ns) {
        static const uint8_t zero[6]{};
        if(!mac || mac[0]&1 || !memcmp(mac,zero,6) || !ssid || !n || n>32 ||
           !channel(mhz).version || dbm>=0 || dbm< -127 || !ns || !interval ||
           !ie || bytes>SHENG_WIFI_SCAN_ELEMENTS_BYTES)return false;
        bool named=false;
        for(unsigned i=0;i<bytes;) {
            if(bytes-i<2 || ie[i+1]>bytes-i-2)return false;
            if(!ie[i]) {
                if(named || ie[i+1]!=n || memcmp(ie+i+2,ssid,n))return false;
                named=true;
            }
            i+=2+ie[i+1];
        }
        if(!named)return false;
        unsigned idx=0;
        while(idx<count && memcmp(entries[idx].result.bssid,mac,6))++idx;
        if(idx==32)return false;
        auto &e=entries[idx];
        if(idx==current && (e.result.ssid_length!=n || memcmp(e.result.ssid,ssid,n) ||
                            e.result.ch.channel!=channel(mhz).channel))return false;
        if(idx==count)++count;
        auto &r=e.result;
        memset(&r,0,sizeof(r));e.when=ns;
        r.version=1;r.ch=channel(mhz);r.rssi=int16_t(dbm);
        r.beacon_interval=uint16_t(interval);r.capability=uint16_t(caps);
        memcpy(r.bssid,mac,6);r.ssid_length=uint8_t(n);memcpy(r.ssid,ssid,n);
        memcpy(r.elements,ie,bytes);r.elements_length=uint16_t(bytes);
        return true;
    }
    void select(const uint8_t *mac,const char *ssid,unsigned n) {
        current=32;
        for(unsigned i=0;i<count && n<=32;++i) {
            const auto &r=entries[i].result;
            if(!memcmp(r.bssid,mac,6) && n==r.ssid_length && !memcmp(r.ssid,ssid,n))current=i;
        }
    }
    // Only copied out after the lock is released. The requesting process
    // supplies neither an address to this method nor an index into the cache.
    int request(Request &q,bool set,uint64_t ns,Reply &out,unsigned &size) {
        size=0;
        if(q.len>dataMax)return EINVAL;
        if(set) {
            if(q.type!=Scan && q.type!=Multi)return EOPNOTSUPP;
            if(!scanned || failed)return EAGAIN;
            cursor=0;
            return 0;
        }
        memset(&out,0,sizeof(out));
        auto *w=out.word;
        auto emit=[&](unsigned len){size=q.len<len?q.len:len;return size?0:EINVAL;};
        auto value=[&](unsigned x){
            if(!q.len){q.value=int32_t(x);return 0;}
            w[0]=1;w[1]=x;return emit(8);
        };
        auto raw=[&](const void *src,unsigned n){
            if(n>sizeof(out.bytes))return EINVAL;
            memcpy(out.bytes,src,n);int rc=emit(n);q.len=n;return rc;
        };
        const Result *ap=up && current<count?&entries[current].result:nullptr;
        switch(q.type) {
        case Power:w[0]=w[1]=1;w[2]=!failed;return emit(24);
        case State:return value(up?4:failed?0:scanned?0:1);
        case Op:return value(1);
        case Auth:w[0]=w[1]=1;w[2]=up?0x10:0;return emit(16);
        case Caps:
            // Report only AES, CCMP and WPA2. No off-channel active scan,
            // MFP, WPA3, AWDL, or asynchronous scan-done dependency.
            sheng_wifi_caps_fill(out.bytes);
            out.bytes[0]&=0x0c;out.bytes[1]&=0x40;
            memset(out.bytes+2,0,SHENG_WIFI_CAPS_BYTES-2);
            {int rc=emit(SHENG_WIFI_CAPS_BYTES);q.len=SHENG_WIFI_CAPS_BYTES;return rc;}
        case Phy:w[0]=1;w[1]=0xf;w[2]=ap?2:0;return emit(12);
        case Ssid:return ap?raw(ap->ssid,ap->ssid_length):ENOENT;
        case Bssid:return ap?raw(ap->bssid,6):ENOENT;
        case Chan:if(!ap)return ENOENT;w[0]=1;memcpy(w+1,&ap->ch,sizeof(Channel));return emit(16);
        case Rssi:
            if(!ap)return ENOENT;
            w[0]=w[1]=1;for(unsigned i=3;i<13;++i)w[i]=uint32_t(int32_t(ap->rssi));
            return emit(52);
        case Driver:case Hardware:{
            const char *name=q.type==Driver?"Gaokun3 W6":"WCN6855";
            memcpy(out.bytes,name,strlen(name));return emit(256);}
        case AssocResult:return value(up?1:failed?2:0);
        case Supported:case HwSupported:
            out.bands.version=1;
            for(auto f:frequencies)out.bands.list[out.bands.count++]=channel(f);
            return emit(sizeof(Channels));
        case Current:case Next:{
            if(q.type==Current && !ap)return ENOENT;
            if(!q.len)return EINVAL;
            for(;;) {
                if(q.type==Next && cursor>=count){cursor=0;return EIO;}
                const auto &e=entries[q.type==Current?current:cursor++];
                const uint64_t age=(ns>=e.when)?(ns-e.when)/1000000ULL:UINT64_MAX;
                // WifiScanPolicy.h keeps the joined BSS visible until a link-down.
                const auto ageMs=ap==&e.result?0U:uint32_t(age>UINT32_MAX?UINT32_MAX:age);
                if(q.type==Next && sheng_wifi_held_stale(ageMs))continue;
                auto &r=out.scan;
                memcpy(&r,&e.result,SHENG_WIFI_SCAN_ELEMENTS);
                sheng_wifi_scan_result_stamp(&r,e.result.elements,e.result.elements_length,ageMs,ns,q.len);
                return emit(sizeof(Result));
            }}
        case ChannelInfo:w[0]=1;return emit(16);
        case Connection:case DhcpAllow:
            if(!q.len)return value(q.type==Connection && up);
            w[0]=q.type==Connection && up;return emit(4);
        default:return EOPNOTSUPP;
        }
    }
};
} // namespace gkwlan
