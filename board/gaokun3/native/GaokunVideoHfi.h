// SPDX-License-Identifier: GPL-2.0-only
// SC8280XP Gen1 adapter. System and session packets come from the pinned
// Linux iris driver. QcomIris owns the rings, barriers and doorbells.
#pragma once
#include "GaokunVideoBoot.h"
#include "IrisQueues.h"
#include "QcomIrisVpu.h"
#include "iris_hfi_gen1_defines.h"

namespace gaokun::video::gen1 {
struct iris_core {
    const qcom_iris_vpu_io *io;
    qcom_iris_queues q;
    BootReport *report;
    // The owner lives outside the kernel stack, serialized by gVideoBusy.
    alignas(8) uint32_t packet[QCOM_IRIS_CORE_PKT_SIZE/4];
    bool (*waitIrq)(unsigned)=nullptr;
};
enum Domain { DECODER
#if (defined(GK3_IRIS_ARP_TRIAL) || defined(GK3_IRIS_AVC)) && GK3_IRIS_VT
    , H264_ENCODER
#endif
};
struct iris_inst { uint32_t session_id; Domain domain; };

static inline int iris_hfi_queue_cmd_write_locked(iris_core *core, const void *p, uint32_t n) {
    if (n < 8 || n > QCOM_IRIS_CORE_PKT_SIZE || qcom_iris_queue_write(&core->q,p,n)) return -161;
    core->report->cmd = static_cast<const hfi_pkt_hdr *>(p)->pkt_type;
    qcom_iris_vpu_raise(core->io);
    return 0;
}
#include "IrisSystem.inc"
#include "IrisSession.inc"

// Count known diagnostic terms. Firmware strings, addresses and packet
// bodies are never copied to the journal, sysctl or user space.
inline uint32_t firmwareHints(const volatile uint8_t *bytes,size_t n) {
    if (!bytes) return 0;
    const char *const terms[]={"hung","bse wd","vsp 1","vpp 1","cce 1","timeout","assert","memory",
                              "buffer","corrupt","parse","unsupported","fatal","watchdog","slice","page fault"};
    uint32_t mask=0;
    if (n>512) n=512;
    for (size_t i=0;i<n && bytes[i];++i) {
        for (unsigned j=0;j<sizeof(terms)/sizeof(terms[0]);++j) {
            const char *word=terms[j];
            size_t k=0;
            while (word[k] && i+k<n) {
                uint8_t c=bytes[i+k];
                if (c>='A' && c<='Z') c+='a'-'A';
                if (c!=uint8_t(word[k])) break;
                ++k;
            }
            if (!word[k]) mask|=1u<<j;
        }
    }
    return mask;
}
inline int selectErrors(iris_core &core) {
    // Linux venus_sys_set_debug: restrict the diagnostic queue to
    // ERROR and FATAL. Never run during ordinary VT playback.
    uint32_t words[6]{};
    static_assert(sizeof(words)==sizeof(hfi_sys_set_property_pkt)+4+sizeof(hfi_debug_config));
    pkt_sys_debug_config(reinterpret_cast<hfi_sys_set_property_pkt *>(words),HFI_DEBUG_MODE_QUEUE,
                         HFI_DEBUG_MSG_ERROR|HFI_DEBUG_MSG_FATAL);
    const auto rc=iris_hfi_queue_cmd_write_locked(&core,words,sizeof(words));
    core.report->debugEnabled=!rc;
    return rc;
}
inline int inspectDebug(iris_core &core,unsigned budget) {
    auto &r=*core.report;
    for (unsigned i=0;i<budget;++i) {
        auto *p=core.packet;
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
        // The firmware debug FIFO is independent of the message and
        // command rings. Inspect only the bounded length, never the text.
        const auto *table=reinterpret_cast<const volatile qcom_iris_queue_table *>(core.q.base);
        const auto &q=table->q_hdr[QcomIrisDbgQ];
        const uint32_t old=q.read_idx,posted=q.write_idx;
        constexpr unsigned words=QCOM_IRIS_IFACEQ_QUEUE_SIZE/4;
        if (old>=words || posted>=words) return -163;
        uint32_t declared=0;
        if (r.picture && old!=posted) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const auto *ring=reinterpret_cast<const volatile uint32_t *>(
                core.q.base+sizeof(qcom_iris_queue_table)+QcomIrisDbgQ*QCOM_IRIS_IFACEQ_QUEUE_SIZE);
            declared=ring[old];
        }
#endif
        const int n=qcom_iris_queue_read(&core.q,QcomIrisDbgQ,p,sizeof(core.packet));
        if (n<0) {
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
            // Only tolerate a record the bounded reader already dropped
            // to the observed producer. A zero length, stalled index or
            // ring corruption must still terminate the transaction.
            if (r.picture) {
                r.debugSize=declared;
                r.debugWords=posted>=old?posted-old:words-old+posted;
                if (declared && old!=posted && q.read_idx==posted &&
                    q.write_idx<words && r.debugInvalid<8) {
                    ++r.debugInvalid;
                    continue;
                }
            }
#endif
            return -163;
        }
        if (!n) break;
        ++r.debug;
        if (n>=8 && p[1]==HFI_MSG_SYS_COV) continue;
        constexpr auto head=sizeof(hfi_msg_sys_debug_pkt);
        if (size_t(n)<head || size_t(n)>sizeof(core.packet) || p[0]!=uint32_t(n) ||
            p[1]!=HFI_MSG_SYS_DEBUG || p[3]>size_t(n)-head) {
            ++r.debugInvalid;
            continue;
        }
        r.debugType|=p[2];
        r.debugHints|=firmwareHints(reinterpret_cast<const uint8_t *>(p)+head,p[3]);
    }
    return 0;
}
inline void inspectSfr(iris_core &core) {
    const auto *base=static_cast<const volatile uint8_t *>(core.q.base)+QCOM_IRIS_QUEUE_BYTES;
    const uint32_t bytes=*reinterpret_cast<const volatile uint32_t *>(base);
    if (bytes>4 && bytes<=QCOM_IRIS_SFR_SIZE) core.report->sfrHints=firmwareHints(base+4,bytes-4);
}

inline int waitMessage(iris_core &core) {
    auto &r=*core.report;
    const auto &q=reinterpret_cast<const volatile qcom_iris_queue_table *>(core.q.base)->q_hdr[QcomIrisMsgQ];
    if (core.waitIrq && q.read_idx==q.write_idx) {
        ++r.dec.waits;
        if (!core.waitIrq(500)) {
            ++r.dec.timeout;
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            r.dec.qrd=q.read_idx; r.dec.qwr=q.write_idx;
            if (r.dec.qrd==r.dec.qwr) return -225;
        } else ++r.dec.wakeups;
    }
    r.irq |= qcom_iris_vpu_clear(core.io);
    return qcom_iris_vpu_watchdog(r.irq) ? -162 : 0;
}

inline int receive(iris_core &core, uint32_t expected, uint32_t sid = 0) {
    auto &r = *core.report;
    auto *p = core.packet;
    for (unsigned i=0; i<600; ++i) {
        if (const int rc=waitMessage(core)) return rc;
        if (const int rc=inspectDebug(core,8)) return rc;
        for (unsigned k=0; k<16; ++k) {
            const int n = qcom_iris_queue_read(&core.q,QcomIrisMsgQ,p,sizeof(core.packet));
            if (!n) break;
            if (n < int(sizeof(hfi_pkt_hdr)) || uint32_t(n) != p[0]) return -164;
            const auto length = uint32_t(n);
            ++r.replies;
            r.msg = p[1];
            if (r.msg == HFI_MSG_EVENT_NOTIFY) {
                if (length < sizeof(hfi_msg_event_notify_pkt)) return -165;
                if (p[3] == HFI_EVENT_SYS_ERROR || p[3] == HFI_EVENT_SESSION_ERROR) {
                    r.error = p[4];
                    return -166;
                }
            }
            if (r.msg != expected) {
                // Only one command is outstanding during this probe. An
                // unexpected session acknowledgement cannot belong to it.
                if (r.msg == HFI_MSG_SYS_SESSION_INIT || r.msg == HFI_MSG_SYS_SESSION_END)
                    return -168;
                continue;
            }
            if (sid) {
                // The INIT reply includes num_properties after the session
                // header. END is only the common header. See Gen1 response.c.
                const auto minimum = expected == HFI_MSG_SYS_SESSION_INIT ?
                    sizeof(hfi_msg_session_init_done_pkt) : sizeof(hfi_msg_session_hdr_pkt);
                if (length < minimum) return -167;
                if (p[2] != sid) return -168;
                r.error = p[3];
            } else if (expected == HFI_MSG_SYS_INIT) {
                if (length < sizeof(hfi_msg_sys_init_done_pkt)) return -167;
                r.error = p[2];
            } else if (expected == HFI_MSG_SYS_PROPERTY_INFO) {
                constexpr auto header = sizeof(hfi_msg_sys_property_info_pkt);
                static_assert(firmwareVersionBytes > 1 &&
                              header + firmwareVersionBytes <= QCOM_IRIS_CORE_PKT_SIZE);
                if (length < header + firmwareVersionBytes - 1 || p[2] != 1 ||
                    p[3] != HFI_PROPERTY_SYS_IMAGE_VERSION) return -169;
                const auto *s = reinterpret_cast<const unsigned char *>(p) + header;
                if (!s[0]) return -170;
                unsigned j=0;
                for (; j+1 < sizeof(r.version) && j+1 < firmwareVersionBytes && s[j]; ++j)
                    r.version[j] = (s[j] > 32 && s[j] < 127) ? char(s[j]) : '_';
                r.version[j] = 0;
            } else {
                return -167;
            }
            return r.error ? -171 : 0;
        }
        if (!core.waitIrq) core.io->delay_us(core.io->context, i < 20 ? 50 : 1000);
    }
    return -172;
}

inline int session(iris_core &core, uint32_t id, uint32_t codec, Domain domain=DECODER) {
    iris_inst inst{id,domain};
    auto open = session_open_packet(&inst,codec);
    uint32_t expected=HFI_SESSION_TYPE_DEC;
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    // As in iris_vb2.c, INIT precedes allocating PERSIST or loading
    // resources. This probe stops before STREAMON and submits no buffers.
    if (domain==H264_ENCODER) {
        if (!core.report->encoderProbe || !core.report->separate || id!=3 ||
            core.report->sessions!=2 || core.report->encoderOpened || codec!=HFI_VIDEO_CODEC_H264)
            return -173;
        expected=HFI_SESSION_TYPE_ENC;
    }
#endif
    if (!id || open.session_domain != expected ||
        (codec != HFI_VIDEO_CODEC_H264 && codec != HFI_VIDEO_CODEC_HEVC)) return -173;
    int rc = iris_hfi_queue_cmd_write_locked(&core,&open,sizeof(open));
    if (!rc) rc = receive(core,HFI_MSG_SYS_SESSION_INIT,id);
    if (rc) return rc;
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    if (domain==H264_ENCODER) ++core.report->encoderOpened;
#endif
    hfi_session_pkt end{};
    iris_hfi_gen1_packet_session_cmd(&inst,&end,HFI_CMD_SYS_SESSION_END);
    rc = iris_hfi_queue_cmd_write_locked(&core,&end,sizeof(end));
    if (!rc) rc = receive(core,HFI_MSG_SYS_SESSION_END,id);
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    if (domain==H264_ENCODER) {
        if (!rc) ++core.report->encoderClosed;
        return rc;
    }
#endif
    if (!rc) ++core.report->sessions;
    return rc;
}

inline int probe(iris_core &core, unsigned stage) {
    auto &r = *core.report;
    r.phase = 7;
    int rc = iris_hfi_gen1_sys_init(&core);
    if (!rc) rc = receive(core,HFI_MSG_SYS_INIT);
    if (rc) return rc;
    r.phase = 8;
    rc = iris_hfi_gen1_sys_image_version(&core);
    if (!rc) rc = receive(core,HFI_MSG_SYS_PROPERTY_INFO);
    if (!rc && (r.dec.mode&2)) {
        rc=iris_hfi_gen1_sys_interframe_powercollapse(&core);
        if (!rc) r.dec.mode|=4;
    }
    if (rc || stage < 6) return rc;
    r.phase = 9;
    rc = session(core,1,HFI_VIDEO_CODEC_H264);
    if (rc) return rc;
    r.phase = 10;
    rc=session(core,2,HFI_VIDEO_CODEC_HEVC);
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    if (!rc && r.encoderProbe) {
        if (stage!=6 || core.waitIrq) return -173;
        r.phase=11;
        rc=session(core,3,HFI_VIDEO_CODEC_H264,H264_ENCODER);
    }
#endif
    return rc;
}
} // namespace gaokun::video::gen1
