// SPDX-License-Identifier: BSD-2-Clause-Patent
// GPU PAS 13, signed qcdxkmsuc8280.mbn. Mirrors the authenticated MDT path
// used by Gaokun3 Linux. No fallback when SCM or authentication fails.
#include "GaokunZap.h"
#include "QcomScm.h"
namespace gaokun {
int authenticate(const Device &d, Zap &z) {
    constexpr uint64_t base = 0x8bf00000, extent = 4096, metaAt = 0x10000;
    constexpr unsigned gpuPas = 13;
    // Reserve the unmapped CPU page between scratch and the SQE. Its PA is
    // part of the contiguous, pinned command allocation verified in prepare.
    static_assert(scratchVa - ringVa + 0x4000 <= metaAt && metaAt + 0x4000 <= sqeVa - ringVa);
    const auto &cmd = d.in.command;
    const auto &owner = d.owner;
    if (d.step != Step::CpZap || !d.retain || d.poisoned || !d.claimed ||
        !owner.publish || !owner.healthy || !owner.barrier || !z.pas || !z.stageAndUnmap ||
        z.stage != Zap::Empty || !cmd.cpu || !cmd.pa || cmd.bytes != commandBytes ||
        (cmd.pa & 0x3fff) || cmd.pa > (1ULL << 36) - commandBytes ||
        !d.in.zap.data || d.in.zap.bytes != 14392 || !d.zap.relocatable ||
        d.zap.count != 3 || d.segments != 1 || d.metadataBytes != 6708 ||
        qcom_mdt_span(&d.zap) != extent) return -80;
    const auto &s = d.zap.segment[2];
    uint64_t off = 0;
    if (!s.load || s.file_offset != 0x3000 || s.file_size != 0x838 || s.memory_size != 0x838 ||
        s.file_offset + s.file_size != d.in.zap.bytes ||
        qcom_mdt_place(&d.zap, 2, base, extent, &off) || off) return -81;
    auto unhealthy = [&]() {return owner.healthy(owner.cookie) != 0;};
    auto call = [&](uint32_t op, uint32_t args, uint64_t b, uint64_t c) {
        z.monitor = -1;
        z.service = UINT64_MAX;
        return !unhealthy() && z.pas(op, args, gpuPas, b, c, &z.monitor, &z.service) &&
               !z.monitor && !z.service && !unhealthy();
    };
    if (unhealthy()) return -82;
    z.stage = Zap::Metadata;
    Span meta{static_cast<uint8_t *>(cmd.cpu) + metaAt, cmd.pa + metaAt, 0x4000};
    __builtin_memset(meta.cpu, 0, meta.bytes);
    __builtin_memcpy(meta.cpu, d.metadata, d.metadataBytes);
    if (owner.publish(owner.cookie, &meta) || owner.barrier(owner.cookie)) return -83;
    if (!call(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2,QCOM_SCM_VAL,QCOM_SCM_RW,0),meta.pa,0))
        return -84;
    z.stage = Zap::Setup;
    if (!call(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3,0,0,0),base,extent)) return -85;
    z.stage = Zap::StageImage;
    const Image image{d.in.zap.data + s.file_offset, size_t(s.file_size)};
    if (z.stageAndUnmap(z.cookie,base,image,extent) || owner.barrier(owner.cookie)) return -86;
    z.stage = Zap::Auth;
    if (!call(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1,0,0,0),0,0)) return -87;
    z.stage = Zap::Verified;
    return 0;
}
} // namespace gaokun
