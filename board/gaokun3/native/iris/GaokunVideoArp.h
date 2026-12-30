// SPDX-License-Identifier: GPL-2.0-only
// SC8280XP gaokun3/linux iris_buffer.c and arm-smmu-qcom.c.
#pragma once
#include <stdint.h>
#include "GaokunEncoderSlots.h"
#include <stddef.h>
#include <string.h>
namespace gaokun::video::arp {
using u64=uint64_t;
using u32=uint32_t;
using __le32=uint32_t;
using __le64=uint64_t;
struct Access {u32 vmid,perm;};
#define BIT(n) (1ULL<<(n))
#define ALIGN(n,v) (((n)+(v)-1)&~((v)-1ULL))
#define SZ_64 64
#define BITS_PER_TYPE(t) int(8*sizeof(t))
#define cpu_to_le32(a) uint32_t(a)
#define cpu_to_le64(a) uint64_t(a)
#include "IrisArpAcl.inc"
#undef BIT
#undef ALIGN
#undef SZ_64
#undef BITS_PER_TYPE
#undef cpu_to_le32
#undef cpu_to_le64
static_assert(sizeof(qcom_scm_current_perm_info)==24 && sizeof(qcom_scm_mem_map_info)==16);
static_assert(SCM_SMC_N_EXT_ARGS==7 && kAssignInfo==0x1117);
static constexpr u64 page=16384, limit=1ull<<36;
#ifdef GK3_IRIS_AVC
static constexpr u64 arpBytes=gk_enc_backing*gk_enc_slots;
#else
static constexpr u64 arpBytes=gk_enc_backing;
#endif
static constexpr u32 hlos=QCOM_SCM_VMID_HLOS,cp=0xb;
enum class Region {table,buffer};
enum class Direction {grant,reclaim};
struct Block {
    u64 base;
    size_t size;
    bool valid(size_t exact) const {
        return base && !(base&(page-1)) && size==exact && base<=limit-exact;
    }
};
// The caller chooses only the role and direction. It never supplies ACLs or
// shares the control page as part of the target region.
inline bool prepare(unsigned char *cpu,Block control,Block target,Region kind,Direction op,u64 args[4]) {
    if (!cpu || !args || (uintptr_t(cpu)&63) || !control.valid(page) ||
        (kind!=Region::table && kind!=Region::buffer) || (op!=Direction::grant && op!=Direction::reclaim) ||
        !target.valid(kind==Region::table ? page : arpBytes) ||
        (control.base<target.base+target.size && target.base<control.base+page)) return false;
    memset(cpu,0,256);
    const bool table=kind==Region::table,grant=op==Direction::grant;
    const Access tableAcl[]={{hlos,QCOM_SCM_PERM_RW},{cp,QCOM_SCM_PERM_READ}};
    const Access payload{cp,QCOM_SCM_PERM_RW}, home{hlos,QCOM_SCM_PERM_RWX};
    const u64 h=1ull<<hlos,c=1ull<<cp;
    pack_acl(cpu,control.base,target.base,target.size,grant ? h : table ? (h|c) : c,
             !grant ? &home : table ? tableAcl : &payload,grant && table ? 2 : 1,args);
    return true;
}
} // namespace gaokun::video::arp
