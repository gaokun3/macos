// SPDX-License-Identifier: BSD-2-Clause-Patent
// One serialized MHI owner from pre-M0 to WLAN_MODE. No device interrupt
// callbacks, allocation or file access inside an ER or QRTR callback.
#pragma once
#include "GaokunWifiMhiTransport.h"
#include "GaokunWifiQmi.h"
#include "GaokunWifiBdf.h"
#include "GaokunWifiPaging.h"
#include "GaokunWifiSmmu.h"

namespace gaokun::wifi::link {
namespace T = transport;
namespace Q = qmi;
namespace P = GaokunWifi::Paging;
namespace W = GaokunWifi::Smmu;
namespace B = GaokunWifiBdf;

// Preserve the exact #12721 image, vector and MSI page offsets. All extra
// pages are distinct 16 KiB XNU allocations, described by 4 KiB IOVAs.
constexpr unsigned first = P::kControlPages + P::kPages;
constexpr unsigned m3Bytes = 266684;
constexpr unsigned m3Pages = (m3Bytes+4095)/4096;
static_assert(first+T::kControlPages+m3Pages==W::kQmiPrefix);
constexpr unsigned memPages = W::kQmiPoolPages;
constexpr unsigned backingBytes=(memPages*4096U+W::kPage-1U)&~(W::kPage-1U);
constexpr uint64_t transportBase = W::kWifiIova + first*4096ULL;
constexpr uint64_t m3Base = transportBase + T::kControlBytes;
constexpr uint64_t poolBase = W::kWifiIova + W::kQmiPoolIndex*4096ULL;
constexpr uint64_t poolEnd = W::kWifiIova + W::kQmiExtent*4096ULL;
static_assert(poolBase>=m3Base+m3Pages*4096ULL && !(poolBase&65535));
static_assert(poolEnd-poolBase==memPages*4096ULL && poolEnd<=0x100000000ULL);
static_assert(!(transportBase&4095) && !(T::kControlBytes&16383) && !(poolBase&16383));

struct Files {
    const uint8_t *board=nullptr;
    size_t length=0;
    uint32_t subsystem=0;
};
enum class Phase : unsigned { Boot, Start20, Start21, Rx, Qmi, Ready, Quarantined };
enum class Error : unsigned { None, Bootstrap, Link, Smmu, Transport, Mission, Timeout,
                              RxOverflow, Send, Protocol, Memory, Target, Board, Regdb, Msi };
struct Burst {
    unsigned count;
    uint32_t len[T::kIpcrUsable];
    uint8_t data[T::kIpcrUsable][T::kIpcrBufferBytes];
};

enum class MemoryStatus : unsigned { Ok, Invalid, Type, Capacity, Encode };
struct MemoryInfo {
    MemoryStatus result=MemoryStatus::Ok;
    uint32_t pages=0;
    uint32_t types[2]{},sizes[2]{};
};
inline bool assign(const Q::RequestMemInd &request, Q::MemSegResp *out, MemoryInfo &info) {
    info={};
    if(!out || !request.count || request.count>Q::kMaxMemSegs) {
        info.result=MemoryStatus::Invalid;
        return false;
    }
    for(unsigned i=0;i<request.count;++i) {
        const auto &seg=request.segs[i];
        if(i<2) {info.types[i]=seg.type;info.sizes[i]=seg.size;}
        info.pages+=unsigned((uint64_t(seg.size)+4095)/4096);
        if(!seg.size)info.result=MemoryStatus::Invalid;
        // Linux ath11k/qmi.h also declares PAGEABLE_MEM_REGION_TYPE (9).
        else if(seg.type>Q::MemTypeDpd && seg.type!=Q::MemTypePageable)
            info.result=MemoryStatus::Type;
    }
    if(info.result!=MemoryStatus::Ok)return false;
    if(info.pages>memPages){info.result=MemoryStatus::Capacity;return false;}
    uint64_t next=poolBase;
    for(unsigned i=0;i<request.count;++i) {
        const auto &seg=request.segs[i];
        const uint64_t aligned=(uint64_t(seg.size)+4095)&~4095ULL;
        if(aligned>poolEnd-next){info.result=MemoryStatus::Capacity;return false;}
        out[i]={next,seg.size,seg.type,0};
        next+=aligned;
    }
    return true;
}

template<class Bar> class Session final : public T::RxSink {
public:
    T::Controller<Bar> ctl;
    Q::W4QmiSession qmi;
    Phase phase=Phase::Boot;
    Error error=Error::None;
    unsigned bdfChunks=0, regChunks=0, memoryCount=0;
    uint64_t memoryBytes=0;
    MemoryInfo memoryInfo{};
    Files files{};
    Burst *burst=nullptr; // allocated by the wired owner before BME
    bool startQmi=false, startCe=false;

    // The quarantined owner retains these exact RESPOND_MEM assignments.
    const Q::MemSegResp *assignedSegments() const { return segments; }

    bool fail(Error e) {
        if(error==Error::None)error=e;
        phase=Phase::Quarantined;
        ctl.quarantine(e==Error::Timeout ? T::kTimeout :
                       e==Error::Link ? T::kLinkLost : T::kMhiNotRunning);
        return false;
    }
    bool begin() {
        if(phase!=Phase::Boot || ctl.halted() || !burst)return fail(Error::Bootstrap);
        burst->count=0;
        phase=Phase::Start20;
        return ctl.sendStart(T::kChanIpcrOut) || fail(Error::Transport);
    }
    bool poll(Bar &bar) {
        if(phase==Phase::Quarantined || phase==Phase::Boot)return false;
        ctl.service(bar,this);
        if(ctl.halted())return fail(Error::Transport);
        if(phase==Phase::Start20 && ctl.startedOut()) {
            phase=Phase::Start21;
            if(!ctl.sendStart(T::kChanIpcrIn))return fail(Error::Transport);
        } else if(phase==Phase::Start21 && ctl.startedIn()) {
            if(!ctl.postRx())return fail(Error::Transport);
            phase=Phase::Rx;
            if(startQmi) {
                phase=Phase::Qmi;
                // Like qwz, send HELLO over IPCR. NEW_LOOKUP is local to
                // Linux's namespace service, never an outbound WLFW RPC.
                if(!qmi.start(tx,reply,startCe) || !send(tx))return fail(Error::Send);
            }
        }
        // Controller::service must finish recycling all TX/RX and ER entries
        // before we can reenter the command/transfer doorbell path.
        for(unsigned i=0;startQmi && i<burst->count;++i) {
            if(!receive(burst->data[i],burst->len[i]))return false;
        }
        burst->count=0;
        return true;
    }
    void onRx(const uint8_t *data,uint32_t len) override {
        if(!burst || burst->count>=T::kIpcrUsable || !data || !len ||
           len>T::kIpcrBufferBytes) { fail(Error::RxOverflow); return; }
        const auto idx=burst->count++;
        burst->len[idx]=len;
        memcpy(burst->data[idx],data,len);
    }
private:
    Q::W4TxPacket tx{},reply{};
    Q::MemSegResp segments[Q::kMaxMemSegs]{};
    bool greeted=false;
    bool send(const Q::W4TxPacket &pkt) {
        if(!pkt.len)return true;
        if(pkt.len>sizeof(pkt.bytes) || !ctl.sendFrame(pkt.bytes,uint32_t(pkt.len)))return fail(Error::Send);
        return true;
    }
    bool sendFiles() {
        const auto &cap=qmi.targetCap();
        B::Query q{};
        q.subsystemVendor=uint16_t(files.subsystem);
        q.subsystemDevice=uint16_t(files.subsystem>>16);
        q.boardId=cap.hasBoardInfo ? cap.boardId : 255U;
        if(!cap.hasChipInfo || cap.chipId!=18 || !files.subsystem ||
           files.subsystem==UINT32_MAX)return fail(Error::Target);
        q.chipId=cap.chipId;
        B::Slice bdf{},reg{};
        if(B::resolveBoardData(files.board,files.length,q,&bdf)!=B::StatusOk ||
           bdf.matchLevel!=B::MatchExactVariant || !bdf.isElf || !bdf.len)return fail(Error::Board);
        if(B::resolveRegdbData(files.board,files.length,nullptr,0,q,&reg)!=B::StatusOk ||
           !reg.len || (reg.matchLevel!=B::MatchExactVariant &&
                        reg.matchLevel!=B::MatchFallbackBusOnly))return fail(Error::Regdb);
        return qmi.supplyFirmwareBlobs(bdf.data,uint32_t(bdf.len),reg.data,uint32_t(reg.len),
                                       m3Base,m3Bytes,tx) || fail(Error::Protocol);
    }
    bool receive(const uint8_t *p,uint32_t len) {
        Q::QrtrHdrV1 hdr{};
        if(!Q::decodeQrtrFrame(p,len,hdr,nullptr,nullptr))return fail(Error::Protocol);
        if(hdr.type==Q::QrtrHello && !greeted) {
            Q::QrtrCtrlPkt hello{};
            hello.cmd=Q::QrtrHello;
            tx.len=Q::encodeQrtrCtrl(Q::kQrtrHostNode,hdr.srcNode,hello,tx.bytes,sizeof(tx.bytes));
            greeted=true;
            if(!tx.len || !send(tx))return fail(Error::Send);
        }
        if(!qmi.onRxFrame(p,len,tx,reply))return fail(Error::Protocol);
        if(!send(reply))return false;
        if(qmi.stage()==Q::W4Stage::NeedMemAlloc) {
            const auto &request=qmi.requestedMem();
            memoryBytes=request.totalBytes;
            memoryCount=request.count;
            if(!assign(request,segments,memoryInfo))return fail(Error::Memory);
            if(!qmi.supplyMemSegments(segments,request.count,tx)) {
                memoryInfo.result=MemoryStatus::Encode;
                return fail(Error::Memory);
            }
        } else if(qmi.stage()==Q::W4Stage::SendBdf && !sendFiles())return false;
        if(!send(tx))return false;
        if(tx.len && qmi.stage()==Q::W4Stage::WaitBdfResp)++bdfChunks;
        if(tx.len && qmi.stage()==Q::W4Stage::WaitRegdbResp)++regChunks;
        if(qmi.stage()==Q::W4Stage::Ready)phase=Phase::Ready;
        return true;
    }
};
} // namespace gaokun::wifi::link
